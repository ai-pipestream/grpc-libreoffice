// Golden-stream tests for the consumer-side docling mapper: hand-authored
// StreamPagesResponse sequences in, one docling-parity Document out. No
// LibreOffice involved; the worker-driven integration lives in
// worker_render_test.cpp.

#include <cstdlib>
#include <print>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "docling_map.h"

namespace {

namespace officev1 = ai::pipestream::office::v1;
namespace docv1 = ai::pipestream::document::v1;

void require(bool condition, const std::string& what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    std::exit(1);
  }
}

void require_integrity(const grlibre::DoclingMapper& mapper,
                       const std::string& what) {
  std::vector<std::string> errors =
      grlibre::docling_integrity_errors(mapper.document());
  for (const std::string& error : errors) {
    std::println(stderr, "integrity: {}", error);
  }
  require(errors.empty(), what + ": ref tree is well formed");
}

const docv1::TextItemBase& base_of(const docv1::BaseTextItem& item) {
  switch (item.item_case()) {
    case docv1::BaseTextItem::kTitle: return item.title().base();
    case docv1::BaseTextItem::kSectionHeader:
      return item.section_header().base();
    case docv1::BaseTextItem::kListItem: return item.list_item().base();
    case docv1::BaseTextItem::kFormula: return item.formula().base();
    case docv1::BaseTextItem::kFieldHeading: return item.field_heading().base();
    case docv1::BaseTextItem::kFieldValue: return item.field_value().base();
    default: return item.text().base();
  }
}

// Finds the first text item carrying the given label.
const docv1::TextItemBase* find_text(const docv1::Document& document,
                                     docv1::DocItemLabel label) {
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.label() == label) return &base;
  }
  return nullptr;
}

officev1::StreamPagesResponse info_event(const std::string& type, int pages,
                                         long page_height) {
  officev1::StreamPagesResponse event;
  officev1::DocumentInfo* info = event.mutable_document_info();
  info->set_document_id("doc-1");
  info->set_source_format("fodt");
  info->set_document_type(type);
  info->set_page_count(pages);
  for (int i = 0; i < pages; i++) {
    officev1::PageRect* rect = info->add_page_rects();
    rect->set_x_twips(284);
    rect->set_y_twips(284 + i * (page_height + 568));
    rect->set_width_twips(12240);
    rect->set_height_twips(page_height);
  }
  return event;
}

officev1::StreamPagesResponse status_event(const std::string& warning) {
  officev1::StreamPagesResponse event;
  event.mutable_status()->set_state(officev1::RenderStatus::STATE_OK);
  if (!warning.empty()) event.mutable_status()->add_warnings(warning);
  return event;
}

void add_run(officev1::Paragraph* paragraph, const std::string& text,
             long long offset) {
  officev1::TextRun* run = paragraph->add_runs();
  run->set_text(text);
  run->set_char_offset(offset);
  run->set_char_length(static_cast<long long>(text.size()));
}

void verify_writer_stream() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 2, 15840));

  {
    officev1::StreamPagesResponse event;
    officev1::DocumentMetadata* meta = event.mutable_metadata();
    meta->set_title("Mapped Title");
    meta->set_author("Author A");
    meta->set_language("en-US");
    (*meta->mutable_statistics())["WordCount"] = 42;
    mapper.consume(event);
  }
  {
    // The document title paragraph.
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_style("Title");
    paragraph->set_list_level(-1);
    paragraph->set_char_offset(0);
    add_run(paragraph, "Mapped Title", 0);
    mapper.consume(event);
  }
  {
    // A level-2 heading.
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_style("Heading 2");
    paragraph->set_outline_level(2);
    paragraph->set_list_level(-1);
    paragraph->set_char_offset(13);
    add_run(paragraph, "Section", 13);
    mapper.consume(event);
  }
  {
    // A list item.
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_list_level(0);
    paragraph->set_char_offset(21);
    add_run(paragraph, "First entry", 21);
    mapper.consume(event);
  }
  {
    // A body paragraph wrapping across both pages, with measured lines.
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_list_level(-1);
    paragraph->set_page_index(0);
    paragraph->set_char_offset(33);
    add_run(paragraph, "Body text that wraps.", 33);
    officev1::LineBox* first = paragraph->add_line_rects();
    first->set_page_index(0);
    first->set_x_twips(1417);
    first->set_y_twips(1417);
    first->set_width_twips(9000);
    first->set_height_twips(276);
    // Measured character boundaries: the first line is "Body text", the
    // wrap consuming the space after it.
    first->set_char_start(0);
    first->set_char_end(9);
    officev1::LineBox* second = paragraph->add_line_rects();
    second->set_page_index(1);
    second->set_x_twips(1417);
    second->set_y_twips(18109);
    second->set_width_twips(4000);
    second->set_height_twips(276);
    // Boundaries left at the default [0, 0): the mapper must treat this
    // like the -1 sentinel and keep the full item span.
    mapper.consume(event);
  }
  {
    // A 2x2 table with one split cell outside the base grid.
    officev1::StreamPagesResponse event;
    officev1::TableData* table = event.mutable_table();
    table->set_rows(2);
    table->set_columns(2);
    table->set_page_index(0);
    const char* names[] = {"A1", "B1", "A2", "B2"};
    for (int i = 0; i < 4; i++) {
      officev1::TableCellData* cell = table->add_cells();
      cell->set_row(i / 2);
      cell->set_column(i % 2);
      cell->set_name(names[i]);
      cell->set_text("cell " + std::string(names[i]));
    }
    {
      // Per-cell line rectangles on A1: two lines whose union becomes the
      // cell bbox, page-local.
      officev1::TableCellData* a1 = table->mutable_cells(0);
      officev1::LineBox* first = a1->add_line_rects();
      first->set_page_index(0);
      first->set_x_twips(1500);
      first->set_y_twips(5000);
      first->set_width_twips(2000);
      first->set_height_twips(276);
      officev1::LineBox* second = a1->add_line_rects();
      second->set_page_index(0);
      second->set_x_twips(1500);
      second->set_y_twips(5276);
      second->set_width_twips(1200);
      second->set_height_twips(276);
    }
    officev1::TableCellData* split = table->add_cells();
    split->set_row(-1);
    split->set_column(-1);
    split->set_name("B2.1");
    split->set_text("split text");
    // A vertical merge anchored at A1 covering both rows.
    table->mutable_cells(0)->set_row_span(2);
    // A cell name that anchors nowhere has no place in the grid.
    officev1::TableCellData* stray = table->add_cells();
    stray->set_row(-1);
    stray->set_column(-1);
    stray->set_name("?");
    stray->set_text("stray text");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedImage* image = event.mutable_embedded_image();
    image->set_page_index(0);
    image->set_name("Image1");
    image->set_mime_type("image/png");
    image->set_data("PNGBYTES");
    image->mutable_anchor()->set_x(2000);
    image->mutable_anchor()->set_y(3000);
    image->set_width_twips(1440);
    image->set_height_twips(720);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Footnote* footnote = event.mutable_footnote();
    footnote->set_label("1");
    footnote->set_page_index(0);
    officev1::TextRun* run = footnote->add_runs();
    run->set_text("The note.");
    run->set_char_offset(-1);
    run->set_char_length(9);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::HeaderFooter* header = event.mutable_header_footer();
    header->set_page_style("Standard");
    officev1::Paragraph* paragraph = header->add_paragraphs();
    officev1::TextRun* run = paragraph->add_runs();
    run->set_text("Running header");
    run->set_char_offset(-1);
    run->set_char_length(14);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::TextFrame* frame = event.mutable_text_frame();
    frame->set_name("Frame1");
    frame->set_page_index(0);
    frame->mutable_anchor()->set_x(8000);
    frame->mutable_anchor()->set_y(2000);
    frame->set_width_twips(2000);
    frame->set_height_twips(1000);
    frame->set_chain_next("Frame2");
    officev1::TextRun* run = frame->add_runs();
    run->set_text("Frame text");
    run->set_char_offset(-1);
    run->set_char_length(10);
    mapper.consume(event);
  }
  {
    // A draw-page group container followed by its two children: a
    // text-bearing shape anchored by model position, and a nested image.
    officev1::StreamPagesResponse event;
    officev1::Shape* group = event.mutable_shape();
    group->set_name("Group1");
    group->set_page_index(0);
    group->set_z_order(3);
    group->set_is_group(true);
    group->mutable_position()->set_x(4000);
    group->mutable_position()->set_y(6000);
    group->set_width_twips(3000);
    group->set_height_twips(2000);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Shape* child = event.mutable_shape();
    child->set_name("Child1");
    child->set_page_index(-1);
    child->set_z_order(0);
    child->set_group_path("3");
    child->mutable_position()->set_x(4200);
    child->mutable_position()->set_y(6200);
    child->set_width_twips(1000);
    child->set_height_twips(500);
    officev1::TextRun* run = child->add_runs();
    run->set_text("grouped text");
    run->set_char_offset(-1);
    run->set_char_length(12);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedImage* nested = event.mutable_embedded_image();
    nested->set_index(1);
    nested->set_page_index(-1);
    nested->set_name("NestedImg");
    nested->set_mime_type("image/png");
    nested->set_data("PNGBYTES2");
    nested->set_group_path("3");
    mapper.consume(event);
  }
  {
    // An embedded bar chart.
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
    object->set_page_index(0);
    object->set_name("Chart1");
    object->mutable_anchor()->set_x(3000);
    object->mutable_anchor()->set_y(9000);
    object->set_width_twips(5000);
    object->set_height_twips(3000);
    officev1::EmbeddedChart* chart = object->mutable_chart();
    chart->set_kind(officev1::EMBEDDED_CHART_KIND_BAR);
    chart->set_title("Sales");
    chart->add_categories("Q1");
    chart->add_categories("Q2");
    officev1::EmbeddedChartSeries* series = chart->add_series();
    series->set_label("Revenue");
    series->add_values_y(10.5);
    series->add_values_y(12.25);
    officev1::TableData* tabular = chart->mutable_tabular();
    tabular->set_rows(3);
    tabular->set_columns(2);
    mapper.consume(event);
  }
  {
    // An embedded formula.
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_FORMULA);
    object->set_page_index(1);
    object->set_formula("{a} over {b}");
    object->mutable_anchor()->set_x(2000);
    object->mutable_anchor()->set_y(17000);
    mapper.consume(event);
  }
  mapper.consume(status_event("one warning"));

  require(mapper.finished(), "writer: mapper finished");
  require(mapper.warnings().size() == 1 && mapper.warnings()[0] == "one warning",
          "writer: status warnings surfaced");
  require_integrity(mapper, "writer");
  const docv1::Document& document = mapper.document();
  // The worker's warnings travel with the Document itself, attributed to
  // this collector, so a Document stored or forwarded without its response
  // envelope still says what went wrong while it was read.
  require(document.warnings_size() == 1 &&
              document.warnings(0).message() == "one warning" &&
              document.warnings(0).source().collector() == "libreoffice",
          "writer: status warnings are on Document.warnings");

  require(document.name() == "Mapped Title", "writer: name from metadata title");
  require(document.origin().mimetype()
              == "application/vnd.oasis.opendocument.text",
          "writer: origin mimetype from source format");
  require(document.origin().filename() == "doc-1",
          "writer: origin filename from document id");
  require(document.body().meta().language().code() ==
              docv1::HUMAN_LANGUAGE_LABEL_EN,
          "writer: language code parsed from tag");
  require(document.pages_size() == 2, "writer: one PageItem per page rect");
  require(document.pages().at(1).size().height() == 15840.0,
          "writer: page size from page rect");

  const docv1::TextItemBase* title =
      find_text(document, docv1::DOC_ITEM_LABEL_TITLE);
  require(title != nullptr && title->text() == "Mapped Title",
          "writer: Title style paragraph becomes TitleItem");
  const docv1::TextItemBase* heading =
      find_text(document, docv1::DOC_ITEM_LABEL_SECTION_HEADER);
  require(heading != nullptr, "writer: heading becomes SectionHeaderItem");
  bool level_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() == docv1::BaseTextItem::kSectionHeader) {
      level_ok = item.section_header().level() == 2;
    }
  }
  require(level_ok, "writer: section header level equals outline level");
  require(find_text(document, docv1::DOC_ITEM_LABEL_LIST_ITEM) != nullptr,
          "writer: list paragraph becomes ListItem");

  // The wrapping paragraph: one prov per measured line, page-local, TOPLEFT.
  const docv1::TextItemBase* body = nullptr;
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.text() == "Body text that wraps.") body = &base;
  }
  require(body != nullptr && body->prov_size() == 2,
          "writer: one ProvenanceItem per line");
  require(body->prov(0).page_no() == 1 && body->prov(1).page_no() == 2,
          "writer: line prov page numbers");
  require(body->prov(0).bbox().coord_origin() == docv1::COORD_ORIGIN_TOPLEFT,
          "writer: line prov top-left origin");
  require(body->prov(0).bbox().l() == 1417.0 - 284.0,
          "writer: page origin subtracted from line box x");
  require(body->prov(1).bbox().t() == 18109.0 - (284.0 + 15840.0 + 568.0),
          "writer: second page origin subtracted from line box y");
  require(body->prov(1).bbox().t() >= 0
              && body->prov(1).bbox().b()
                  <= document.pages().at(2).size().height(),
          "writer: page-local box inside the page");
  require(body->source_size() == 1
              && body->source(0).collector().collector() == "libreoffice"
              && body->source(0).collector().model() == "lok",
          "writer: text items carry the libreoffice collector source");
  require(body->prov(0).charspan().start() == 0
              && body->prov(0).charspan().end() == 9,
          "writer: measured line narrows its item-relative charspan");
  require(body->prov(1).charspan().start() == 0
              && body->prov(1).charspan().end() == 21,
          "writer: unmeasured line keeps the full item charspan");

  // Table folding.
  require(document.tables_size() == 1, "writer: one TableItem");
  require(document.tables(0).source(0).collector().collector() == "libreoffice",
          "writer: table items carry the libreoffice collector source");
  require(document.pictures(0).source(0).collector().collector() == "libreoffice",
          "writer: picture items carry the libreoffice collector source");
  const docv1::TableItem& table = document.tables(0);
  require(table.data().num_rows() == 2 && table.data().num_cols() == 2,
          "writer: table dimensions");
  require(table.data().table_cells_size() == 5,
          "writer: four base cells plus the anchored split cell");
  require(table.data().grid_size() == 2
              && table.data().grid(1).cells(1).text() == "cell B2",
          "writer: grid populated");
  {
    // The split cell keeps the base-grid position its office name anchors
    // at instead of degrading to text under a custom field.
    const docv1::TableCell* split = nullptr;
    for (const docv1::TableCell& cell : table.data().table_cells()) {
      if (cell.text() == "split text") split = &cell;
    }
    require(split != nullptr, "writer: split cell stays a real cell");
    require(split->start_row_offset_idx() == 1
                && split->start_col_offset_idx() == 1,
            "writer: split cell anchors where its name says");
    require(table.meta().custom_fields().empty(),
            "writer: no table cell rides a value map");
    require(table.data().unplaced_cells_size() == 1
                && table.data().unplaced_cells(0).source_name() == "?"
                && table.data().unplaced_cells(0).text() == "stray text",
            "writer: a cell name anchoring nowhere keeps its text as an "
            "unplaced cell");
  }
  require(table.data().table_cells(0).row_span() == 2
              && table.data().table_cells(0).end_row_offset_idx() == 2,
          "writer: a vertical merge keeps its row span");
  require(table.data().grid(0).cells(0).row_span() == 2,
          "writer: the grid copy keeps the merge span");
  {
    // A1 carried per-cell line rectangles; its bbox is the page-local union
    // of both lines, on table_cells and the grid copy alike.
    const docv1::TableCell& a1 = table.data().table_cells(0);
    require(a1.has_bbox() && a1.bbox().l() == 1500.0 - 284.0
                && a1.bbox().t() == 5000.0 - 284.0
                && a1.bbox().r() == 3500.0 - 284.0
                && a1.bbox().b() == 5552.0 - 284.0
                && a1.bbox().coord_origin() == docv1::COORD_ORIGIN_TOPLEFT,
            "writer: per-cell bbox is the page-local line union");
    require(table.data().grid(0).cells(0).has_bbox()
                && table.data().grid(0).cells(0).bbox().l() == a1.bbox().l(),
            "writer: grid copy keeps the cell bbox");
    require(!table.data().table_cells(1).has_bbox(),
            "writer: cells without line rectangles carry no bbox");
  }

  // Pictures: embedded image, the nested image, and the chart.
  require(document.pictures_size() == 3,
          "writer: images and chart become pictures");
  const docv1::PictureItem& image = document.pictures(0);
  require(image.label() == docv1::DOC_ITEM_LABEL_PICTURE
              && image.image().mimetype() == "image/png"
              && !image.image().data().empty() && image.image().uri().empty(),
          "writer: embedded image bytes ride ImageRef.data, not a URI");
  require(image.prov_size() == 1
              && image.prov(0).bbox().l() == 2000.0 - 284.0,
          "writer: image anchor page-local");
  const docv1::PictureItem& chart = document.pictures(2);
  require(chart.label() == docv1::DOC_ITEM_LABEL_CHART,
          "writer: chart labeled CHART");

  // Draw-page group nesting: the container group, its text child under a
  // wrapper group, and the nested image all chain to the group ref.
  std::string wpg_ref;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "Group1"
        && group.label() == docv1::GROUP_LABEL_PICTURE_AREA) {
      wpg_ref = group.self_ref();
    }
  }
  require(!wpg_ref.empty(), "writer: group container becomes a GroupItem");
  const docv1::GroupItem* child_wrapper = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "Child1") child_wrapper = &group;
  }
  require(child_wrapper != nullptr && child_wrapper->parent().ref() == wpg_ref,
          "writer: grouped shape nests under the group");
  bool child_prov_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() != docv1::BaseTextItem::kText) continue;
    const docv1::TextItemBase& base = item.text().base();
    if (base.text() != "grouped text") continue;
    // Position (4200, 6200) sits on page 0, whose origin is (284, 284).
    child_prov_ok = base.parent().ref() == child_wrapper->self_ref()
        && base.prov_size() == 1 && base.prov(0).page_no() == 1
        && base.prov(0).bbox().l() == 4200.0 - 284.0
        && base.prov(0).charspan().end() == 12;
  }
  require(child_prov_ok,
          "writer: grouped shape prov resolves its page from the position");
  require(document.pictures(1).parent().ref() == wpg_ref,
          "writer: nested image nests under the group");
  bool bar_seen = false;
  bool tabular_seen = false;
  for (const docv1::PictureAnnotation& annotation : chart.annotations()) {
    if (annotation.has_bar_chart()) {
      bar_seen = annotation.bar_chart().bars_size() == 2
          && annotation.bar_chart().bars(0).label() == "Q1"
          && annotation.bar_chart().bars(0).values() == 10.5;
    }
    if (annotation.has_tabular_chart()) tabular_seen = true;
  }
  require(bar_seen, "writer: bar chart annotation typed");
  require(tabular_seen, "writer: tabular chart annotation always present");

  // Formula.
  const docv1::TextItemBase* formula =
      find_text(document, docv1::DOC_ITEM_LABEL_FORMULA);
  require(formula != nullptr && formula->text() == "{a} over {b}",
          "writer: embedded formula becomes FormulaItem");

  // Furniture.
  const docv1::TextItemBase* header =
      find_text(document, docv1::DOC_ITEM_LABEL_PAGE_HEADER);
  require(header != nullptr
              && header->content_layer() == docv1::CONTENT_LAYER_FURNITURE
              && header->parent().ref() == "#/furniture",
          "writer: header lands in furniture");
  require(header->prov_size() == 0, "writer: furniture carries no prov");

  // Footnote stays in body.
  const docv1::TextItemBase* footnote =
      find_text(document, docv1::DOC_ITEM_LABEL_FOOTNOTE);
  require(footnote != nullptr
              && footnote->content_layer() == docv1::CONTENT_LAYER_BODY,
          "writer: footnote is body with FOOTNOTE label");

  // Text frame group: the chain now rides the item that carries the text.
  bool frame_group = false;
  std::string frame_child;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "Frame1" && group.children_size() == 1) {
      frame_group = true;
      frame_child = group.children(0).ref();
    }
  }
  require(frame_group, "writer: frame group wraps its text");
  bool frame_chain = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.self_ref() != frame_child) continue;
    frame_chain = base.shape().name() == "Frame1"
        && base.shape().chain_next() == "Frame2";
  }
  require(frame_chain, "writer: the frame item names its chain successor");
}

void verify_calc_stream() {
  grlibre::DoclingMapper mapper;
  {
    officev1::StreamPagesResponse event = info_event("spreadsheet", 2, 20000);
    // Spreadsheet parts are page-local: origins zero.
    for (auto& rect : *event.mutable_document_info()->mutable_page_rects()) {
      rect.set_x_twips(0);
      rect.set_y_twips(0);
    }
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Sheet* sheet = event.mutable_sheet();
    sheet->set_index(0);
    sheet->set_name("Data");
    sheet->set_visible(true);
    sheet->set_tab_color_rgb(-1);
    sheet->set_used_end_row(2);
    sheet->set_used_end_column(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetRow* row = event.mutable_sheet_row();
    row->set_sheet_index(0);
    row->set_row(0);
    officev1::SheetCell* merged = row->add_cells();
    merged->set_column(0);
    merged->set_type(officev1::SHEET_CELL_TYPE_TEXT);
    merged->set_display("Header");
    merged->set_merged_columns(2);
    merged->set_merged_rows(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetRow* row = event.mutable_sheet_row();
    row->set_sheet_index(0);
    row->set_row(2);
    officev1::SheetCell* value = row->add_cells();
    value->set_column(0);
    value->set_type(officev1::SHEET_CELL_TYPE_VALUE);
    value->set_number(3.5);
    value->set_display("3.5");
    value->set_merged_columns(1);
    value->set_merged_rows(1);
    officev1::SheetCell* formula = row->add_cells();
    formula->set_column(1);
    formula->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    formula->set_formula("=A3*2");
    formula->set_number(7.0);
    formula->set_formula_result(officev1::SHEET_CELL_TYPE_VALUE);
    formula->set_display("7");
    formula->set_merged_columns(1);
    formula->set_merged_rows(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetCellComment* comment = event.mutable_sheet_cell_comment();
    comment->set_sheet_index(0);
    comment->set_row(2);
    comment->set_column(0);
    comment->set_author("Reviewer");
    comment->set_text("check this");
    comment->set_visible(true);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetNamedRange* range = event.mutable_sheet_named_range();
    range->set_name("MyRange");
    range->set_content("$Data.$A$1:$B$3");
    range->set_sheet_index(0);
    range->mutable_range()->set_start_row(0);
    range->mutable_range()->set_start_column(0);
    range->mutable_range()->set_end_row(2);
    range->mutable_range()->set_end_column(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetDatabaseRange* range = event.mutable_sheet_database_range();
    range->set_name("Orders");
    range->set_sheet_index(0);
    range->mutable_range()->set_end_row(2);
    range->mutable_range()->set_end_column(1);
    range->set_contains_header(true);
    range->set_auto_filter(true);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetChart* chart = event.mutable_sheet_chart();
    chart->set_sheet_index(0);
    chart->set_name("Chart 1");
    chart->set_has_column_headers(true);
    officev1::SheetRangeRef* range = chart->add_ranges();
    range->set_end_row(2);
    range->set_end_column(1);
    mapper.consume(event);
  }
  {
    // A hidden second sheet.
    officev1::StreamPagesResponse event;
    officev1::Sheet* sheet = event.mutable_sheet();
    sheet->set_index(1);
    sheet->set_name("Hidden");
    sheet->set_visible(false);
    sheet->set_tab_color_rgb(-1);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));

  require_integrity(mapper, "calc");
  const docv1::Document& document = mapper.document();

  int sheet_groups = 0;
  const docv1::GroupItem* hidden = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_SHEET) {
      sheet_groups++;
      if (group.name() == "Hidden") hidden = &group;
    }
  }
  require(sheet_groups == 2, "calc: one group per sheet");
  require(hidden != nullptr
              && hidden->content_layer() == docv1::CONTENT_LAYER_INVISIBLE,
          "calc: hidden sheet is invisible layer");
  require(document.tables_size() == 2, "calc: one table per sheet");
  const docv1::TableItem& table = document.tables(0);
  require(table.data().num_rows() == 3 && table.data().num_cols() == 2,
          "calc: dimensions from used bounds");
  bool merged_ok = false;
  bool value_ok = false;
  for (const docv1::TableCell& cell : table.data().table_cells()) {
    if (cell.start_row_offset_idx() == 0 && cell.start_col_offset_idx() == 0) {
      merged_ok = cell.col_span() == 2 && cell.text() == "Header";
    }
    if (cell.start_row_offset_idx() == 2 && cell.start_col_offset_idx() == 0) {
      value_ok = cell.text() == "3.5";
    }
  }
  require(merged_ok, "calc: merge span mapped");
  require(value_ok, "calc: value cell display text mapped");
  {
    // Values are typed on the cell now, not stringly keyed beside the grid.
    const docv1::TableCell* a3 = nullptr;
    const docv1::TableCell* b3 = nullptr;
    for (const docv1::TableCell& cell : table.data().table_cells()) {
      if (cell.start_row_offset_idx() != 2) continue;
      if (cell.start_col_offset_idx() == 0) a3 = &cell;
      if (cell.start_col_offset_idx() == 1) b3 = &cell;
    }
    require(a3 != nullptr && a3->value().number() == 3.5,
            "calc: numeric value is typed on the cell");
    require(b3 != nullptr && b3->value().has_number()
                && b3->value().number() == 7.0
                && b3->value().formula_source() == "=A3*2",
            "calc: a formula cell carries its computed number and its source");
    require(table.meta().custom_fields().count("A3") == 0
                && table.meta().custom_fields().count("B3") == 0,
            "calc: no A1-keyed side map beside the grid");
  }
  require(table.comments_size() == 1, "calc: comment referenced from table");
  bool note_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.comment_meta().author() != "Reviewer") continue;
    note_ok = base.comment_meta().shown() && base.prov_size() == 1
        && base.prov(0).grid().row() == 2
        && base.prov(0).grid().sheet() == "Data";
    require(base.meta().custom_fields().empty(),
            "calc: nothing about a cell note rides a value map");
  }
  require(note_ok,
          "calc: a shown cell note says so and sits in the sheet grid");
  require(document.named_ranges_size() == 2,
          "calc: both range declarations are typed on the document");
  const docv1::NamedRange* named = nullptr;
  const docv1::NamedRange* database = nullptr;
  for (const docv1::NamedRange& range : document.named_ranges()) {
    if (range.name() == "MyRange") named = &range;
    if (range.name() == "Orders") database = &range;
  }
  require(named != nullptr && named->kind() == "named"
              && named->range().start().row() == 0
              && named->range().end().col() == 1
              && named->range().start().sheet() == "Data",
          "calc: a named range resolves to a sheet grid span");
  require(database != nullptr && database->kind() == "database"
              && database->has_headers() && !database->has_totals()
              && database->range().end().row() == 2,
          "calc: a database range keeps its span and its header flag");
  require(document.body().meta().custom_fields().count("named_range:MyRange")
              == 0,
          "calc: ranges leave the body custom fields");
  bool chart_ok = false;
  for (const docv1::PictureItem& picture : document.pictures()) {
    if (picture.label() != docv1::DOC_ITEM_LABEL_CHART) continue;
    const docv1::ChartMeta& provenance = picture.chart();
    chart_ok = provenance.sources_size() == 1
        && provenance.sources(0).start().row() == 0
        && provenance.sources(0).end().col() == 1
        && provenance.sources(0).start().sheet() == "Data"
        && provenance.has_column_headers();
  }
  require(chart_ok, "calc: a sheet chart names its data as grid spans");
  require(document.pictures(0).meta().custom_fields().empty(),
          "calc: the chart's source ranges leave the custom fields");
}

// Calc reports one chart twice: a draw-page OLE object with the typed data
// and a sheet chart with the source ranges, joined by the object's storage
// name. Either arrival order folds into one chart picture under its sheet.
void verify_sheet_chart_and_object_fold_into_one_picture() {
  for (bool object_first : {true, false}) {
    const std::string what = object_first ? "object first" : "chart first";
    grlibre::DoclingMapper mapper;
    mapper.consume(info_event("spreadsheet", 1, 20000));
    officev1::StreamPagesResponse object_event;
    {
      officev1::EmbeddedObject* object = object_event.mutable_embedded_object();
      object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
      object->set_page_index(0);
      object->set_name("Sales chart");
      object->set_persist_name("Object 1");
      object->mutable_position()->set_x(100);
      object->mutable_position()->set_y(200);
      object->set_width_twips(3000);
      object->set_height_twips(2000);
      officev1::EmbeddedChart* chart = object->mutable_chart();
      chart->set_kind(officev1::EMBEDDED_CHART_KIND_BAR);
      chart->add_categories("Q1");
      officev1::EmbeddedChartSeries* series = chart->add_series();
      series->set_label("Sales");
      series->add_values_y(10);
    }
    officev1::StreamPagesResponse sheet_event;
    {
      officev1::Sheet* sheet = sheet_event.mutable_sheet();
      sheet->set_index(0);
      sheet->set_name("Data");
      sheet->set_visible(true);
      sheet->set_tab_color_rgb(-1);
    }
    officev1::StreamPagesResponse chart_event;
    {
      officev1::SheetChart* chart = chart_event.mutable_sheet_chart();
      chart->set_sheet_index(0);
      chart->set_name("Object 1");
      chart->set_has_column_headers(true);
      officev1::SheetRangeRef* range = chart->add_ranges();
      range->set_end_row(1);
      range->set_end_column(1);
    }
    if (object_first) {
      mapper.consume(object_event);
      mapper.consume(sheet_event);
      mapper.consume(chart_event);
    } else {
      mapper.consume(sheet_event);
      mapper.consume(chart_event);
      mapper.consume(object_event);
    }
    mapper.consume(status_event(""));
    require_integrity(mapper, "sheet chart " + what);
    const docv1::Document& document = mapper.document();
    require(document.pictures_size() == 1,
            what + ": one chart folds into one picture, got "
                + std::to_string(document.pictures_size()));
    const docv1::PictureItem& picture = document.pictures(0);
    require(picture.label() == docv1::DOC_ITEM_LABEL_CHART,
            what + ": the picture is a chart");
    require(picture.chart().sources_size() == 1
                && picture.chart().sources(0).start().sheet() == "Data"
                && picture.chart().has_column_headers(),
            what + ": the picture names its source range");
    bool has_bars = false;
    for (const docv1::PictureAnnotation& annotation : picture.annotations()) {
      if (annotation.has_bar_chart()) has_bars = true;
    }
    require(has_bars, what + ": the picture carries the typed chart data");
    require(picture.shape().name() == "Sales chart",
            what + ": the picture keeps the shape name");
    require(picture.prov_size() == 1 && picture.prov(0).bbox().r() == 3100,
            what + ": one provenance, the object's box on the sheet");
    const docv1::GroupItem* sheet = nullptr;
    for (const docv1::GroupItem& group : document.groups()) {
      if (group.label() == docv1::GROUP_LABEL_SHEET) sheet = &group;
    }
    require(sheet != nullptr && picture.parent().ref() == sheet->self_ref(),
            what + ": the picture hangs under its sheet");
  }
}

// Each typed bar, pie and scatter annotation holds one series and names it.
void verify_chart_series_are_named() {
  const officev1::EmbeddedChartKind kinds[] = {
      officev1::EMBEDDED_CHART_KIND_BAR, officev1::EMBEDDED_CHART_KIND_PIE,
      officev1::EMBEDDED_CHART_KIND_SCATTER};
  for (officev1::EmbeddedChartKind kind : kinds) {
    const std::string what = officev1::EmbeddedChartKind_Name(kind);
    grlibre::DoclingMapper mapper;
    mapper.consume(info_event("text", 1, 15840));
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
    object->set_page_index(0);
    officev1::EmbeddedChart* chart = object->mutable_chart();
    chart->set_kind(kind);
    chart->add_categories("Q1");
    for (const char* label : {"Alpha", ""}) {
      officev1::EmbeddedChartSeries* series = chart->add_series();
      series->set_label(label);
      series->add_values_x(1);
      series->add_values_y(10);
    }
    mapper.consume(event);
    mapper.consume(status_event(""));
    std::vector<std::pair<bool, std::string>> names;
    for (const docv1::PictureAnnotation& annotation :
         mapper.document().pictures(0).annotations()) {
      if (annotation.has_bar_chart()) {
        names.emplace_back(annotation.bar_chart().has_series_name(),
                           annotation.bar_chart().series_name());
      } else if (annotation.has_pie_chart()) {
        names.emplace_back(annotation.pie_chart().has_series_name(),
                           annotation.pie_chart().series_name());
      } else if (annotation.has_scatter_chart()) {
        names.emplace_back(annotation.scatter_chart().has_series_name(),
                           annotation.scatter_chart().series_name());
      }
    }
    require(names.size() == 2, what + ": one typed annotation per series");
    require(names[0].first && names[0].second == "Alpha",
            what + ": a named series names its annotation");
    require(!names[1].first,
            what + ": an unnamed series leaves series_name unset");
  }
}

// A sheet whose used range starts at M50 folds into a grid of the used
// range only, with the origin saying where grid cell (0, 0) sits.
void verify_sheet_grid_starts_at_its_origin() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("spreadsheet", 2, 20000));
  auto sheet_event = [](int index, const std::string& name, int start_row,
                        int start_col, int end_row, int end_col) {
    officev1::StreamPagesResponse event;
    officev1::Sheet* sheet = event.mutable_sheet();
    sheet->set_index(index);
    sheet->set_name(name);
    sheet->set_visible(true);
    sheet->set_tab_color_rgb(-1);
    sheet->set_used_start_row(start_row);
    sheet->set_used_start_column(start_col);
    sheet->set_used_end_row(end_row);
    sheet->set_used_end_column(end_col);
    for (int column = 0; column <= end_col; column++) {
      sheet->add_column_widths_twips(1000 + column);
    }
    return event;
  };
  auto row_event = [](int sheet, int row, int column, const std::string& text) {
    officev1::StreamPagesResponse event;
    officev1::SheetRow* out = event.mutable_sheet_row();
    out->set_sheet_index(sheet);
    out->set_row(row);
    officev1::SheetCell* cell = out->add_cells();
    cell->set_column(column);
    cell->set_type(officev1::SHEET_CELL_TYPE_TEXT);
    cell->set_display(text);
    return event;
  };
  mapper.consume(sheet_event(0, "Offset", 49, 12, 51, 13));
  mapper.consume(row_event(0, 49, 12, "first"));
  mapper.consume(row_event(0, 51, 13, "last"));
  mapper.consume(sheet_event(1, "Plain", 0, 0, 1, 1));
  mapper.consume(row_event(1, 0, 0, "a1"));
  mapper.consume(status_event(""));
  require_integrity(mapper, "sheet origin");
  const docv1::Document& document = mapper.document();
  require(document.tables_size() == 2, "sheet origin: one table per sheet");
  const docv1::TableData& offset = document.tables(0).data();
  require(offset.num_rows() == 3 && offset.num_cols() == 2,
          "sheet origin: the grid covers the used range only, got "
              + std::to_string(offset.num_rows()) + " by "
              + std::to_string(offset.num_cols()));
  require(offset.has_origin() && offset.origin().row() == 49
              && offset.origin().col() == 12,
          "sheet origin: the origin is M50");
  require(offset.table_cells_size() == 2
              && offset.table_cells(0).start_row_offset_idx() == 0
              && offset.table_cells(0).start_col_offset_idx() == 0
              && offset.table_cells(0).text() == "first"
              && offset.table_cells(1).start_row_offset_idx() == 2
              && offset.table_cells(1).end_col_offset_idx() == 2,
          "sheet origin: cells sit at grid positions relative to the origin");
  require(offset.columns_size() == 2 && offset.columns(0).name() == "M"
              && offset.columns(0).width() == 1012.0,
          "sheet origin: the column schema starts at the origin column");
  require(offset.row_prov_size() == 2 && offset.row_prov(0).grid().row() == 49
              && offset.row_prov(0).grid().col() == 12,
          "sheet origin: row provenance keeps sheet coordinates");
  const docv1::TableData& plain = document.tables(1).data();
  require(!plain.has_origin() && plain.num_rows() == 2,
          "sheet origin: a sheet starting at A1 has no origin");
}

void verify_impress_stream() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("presentation", 1, 21600));
  {
    officev1::StreamPagesResponse event;
    officev1::Slide* slide = event.mutable_slide();
    slide->set_index(0);
    slide->set_name("Slide 1");
    mapper.consume(event);
  }
  auto shape_event = [](officev1::PlaceholderRole role, bool notes) {
    officev1::StreamPagesResponse event;
    officev1::SlideShape* shape = event.mutable_slide_shape();
    shape->set_slide_index(0);
    shape->set_placeholder_role(role);
    shape->set_is_placeholder(role != officev1::PLACEHOLDER_ROLE_NONE);
    shape->set_notes(notes);
    shape->mutable_position()->set_x(1000);
    shape->mutable_position()->set_y(1000);
    shape->set_width_twips(8000);
    shape->set_height_twips(2000);
    return event;
  };
  {
    officev1::StreamPagesResponse event =
        shape_event(officev1::PLACEHOLDER_ROLE_TITLE, false);
    officev1::SlideTextParagraph* paragraph =
        event.mutable_slide_shape()->add_paragraphs();
    officev1::TextRun* run = paragraph->add_runs();
    run->set_text("Deck Title");
    run->set_char_offset(-1);
    run->set_char_length(10);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event =
        shape_event(officev1::PLACEHOLDER_ROLE_OUTLINE, false);
    officev1::SlideShape* shape = event.mutable_slide_shape();
    officev1::SlideTextParagraph* top = shape->add_paragraphs();
    top->set_outline_depth(0);
    officev1::TextRun* top_run = top->add_runs();
    top_run->set_text("Point one");
    top_run->set_char_offset(-1);
    top_run->set_char_length(9);
    officev1::SlideTextParagraph* nested = shape->add_paragraphs();
    nested->set_outline_depth(1);
    officev1::TextRun* nested_run = nested->add_runs();
    nested_run->set_text("Detail");
    nested_run->set_char_offset(-1);
    nested_run->set_char_length(6);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event =
        shape_event(officev1::PLACEHOLDER_ROLE_NOTES, true);
    officev1::SlideTextParagraph* paragraph =
        event.mutable_slide_shape()->add_paragraphs();
    officev1::TextRun* run = paragraph->add_runs();
    run->set_text("Speaker notes");
    run->set_char_offset(-1);
    run->set_char_length(13);
    mapper.consume(event);
  }
  {
    // An empty placeholder is skipped.
    officev1::StreamPagesResponse event =
        shape_event(officev1::PLACEHOLDER_ROLE_SUBTITLE, false);
    event.mutable_slide_shape()->set_is_empty_placeholder(true);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));

  require_integrity(mapper, "impress");
  const docv1::Document& document = mapper.document();
  const docv1::GroupItem* slide = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_SLIDE) slide = &group;
  }
  require(slide != nullptr && slide->name() == "Slide 1",
          "impress: slide group");
  // Title + outline header + outline detail + notes.
  require(document.texts_size() == 4, "impress: empty placeholder skipped");
  const docv1::TextItemBase* title =
      find_text(document, docv1::DOC_ITEM_LABEL_TITLE);
  require(title != nullptr && title->parent().ref() == slide->self_ref(),
          "impress: title under slide group");
  require(title->prov_size() == 1 && title->prov(0).page_no() == 1
              && title->prov(0).bbox().l() == 1000.0,
          "impress: slide prov page-local as-is");
  require(find_text(document, docv1::DOC_ITEM_LABEL_SECTION_HEADER) != nullptr,
          "impress: outline depth 0 is a section header");
  require(find_text(document, docv1::DOC_ITEM_LABEL_LIST_ITEM) != nullptr,
          "impress: outline depth 1 is a list item");
  const docv1::TextItemBase* notes = nullptr;
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.content_layer() == docv1::CONTENT_LAYER_NOTES) notes = &base;
  }
  require(notes != nullptr && notes->text() == "Speaker notes",
          "impress: notes shape on the notes layer");
  require(notes->prov_size() == 0, "impress: notes carry no slide-page prov");
}

void verify_draw_stream() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("drawing", 1, 21600));
  auto shape = [](int z, const std::string& path, const std::string& type,
                  bool group, bool text) {
    officev1::StreamPagesResponse event;
    officev1::DrawingShape* out = event.mutable_drawing_shape();
    out->set_page_index(0);
    out->set_z_order(z);
    out->set_group_path(path);
    out->set_shape_type(type);
    out->set_is_group(group);
    out->set_has_text(text);
    out->mutable_position()->set_x(100);
    out->mutable_position()->set_y(200);
    out->set_width_twips(1000);
    out->set_height_twips(500);
    if (text) {
      officev1::TextRun* run = out->add_runs();
      run->set_text("Label");
      run->set_char_offset(-1);
      run->set_char_length(5);
    }
    return event;
  };
  mapper.consume(shape(0, "", "com.sun.star.drawing.RectangleShape", false,
                       false));
  mapper.consume(shape(1, "", "com.sun.star.drawing.GroupShape", true, false));
  mapper.consume(shape(0, "1", "com.sun.star.drawing.TextShape", false, true));
  mapper.consume(status_event(""));

  require_integrity(mapper, "draw");
  const docv1::Document& document = mapper.document();
  require(document.groups_size() == 1
              && document.groups(0).label() == docv1::GROUP_LABEL_PICTURE_AREA,
          "draw: group shape becomes picture-area group");
  require(document.pictures_size() == 1
              && document.pictures(0).parent().ref() == "#/body",
          "draw: plain shape becomes a body picture");
  require(document.texts_size() == 1, "draw: text shape becomes a text item");
  const docv1::TextItemBase& text = base_of(document.texts(0));
  require(text.parent().ref() == document.groups(0).self_ref(),
          "draw: group_path attaches the child under its group");
  require(text.prov_size() == 1 && text.prov(0).bbox().l() == 100.0,
          "draw: page-local geometry kept as-is");
}

void verify_partial_stream() {
  grlibre::DoclingMapper mapper;
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentInfo* info = event.mutable_document_info();
    info->set_source_format("fodt");
    info->set_document_type("text");
    info->set_page_count(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    event.mutable_metadata()->set_title("Only Metadata");
    mapper.consume(event);
  }
  mapper.consume(status_event(""));

  require_integrity(mapper, "partial");
  const docv1::Document& document = mapper.document();
  require(mapper.finished(), "partial: finished");
  require(document.name() == "Only Metadata", "partial: root populated");
  require(document.texts_size() == 0 && document.tables_size() == 0
              && document.pictures_size() == 0 && document.groups_size() == 0,
          "partial: arenas empty");
}

// Comments, tracked changes, bookmarks, form fields, and run hyperlinks
// fold into the comment section, the body metadata, and the form area.
void verify_marks_stream() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_index(0);
    paragraph->set_page_index(0);
    paragraph->set_list_level(-1);
    paragraph->set_page_number_offset(-1);
    paragraph->set_char_offset(0);
    officev1::TextRun* plain = paragraph->add_runs();
    plain->set_text("See ");
    plain->set_char_offset(0);
    plain->set_char_length(4);
    officev1::TextRun* linked = paragraph->add_runs();
    linked->set_text("the docs");
    linked->set_char_offset(4);
    linked->set_char_length(8);
    linked->set_hyperlink_url("https://example.test/docs");
    linked->set_hyperlink_target("_blank");
    officev1::TextRun* linked_bold = paragraph->add_runs();
    linked_bold->set_text(" now");
    linked_bold->set_char_offset(12);
    linked_bold->set_char_length(4);
    linked_bold->set_weight(150.0f);
    linked_bold->set_hyperlink_url("https://example.test/docs");
    linked_bold->set_hyperlink_target("_blank");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Comment* comment = event.mutable_comment();
    comment->set_index(0);
    comment->set_name("cmt1");
    comment->set_author("Alice");
    comment->set_initials("A");
    comment->set_epoch_ms(1700000000000);
    comment->set_text("Please fix");
    comment->set_resolved(true);
    comment->set_char_start(4);
    comment->set_char_end(12);
    comment->set_anchored_text("the docs");
    comment->set_page_index(0);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::TrackedChange* change = event.mutable_tracked_change();
    change->set_index(0);
    change->set_kind(officev1::TRACKED_CHANGE_KIND_INSERT);
    change->set_kind_name("Insert");
    change->set_author("Bob");
    change->set_char_start(0);
    change->set_char_end(4);
    change->set_changed_text("See ");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Bookmark* bookmark = event.mutable_bookmark();
    bookmark->set_index(0);
    bookmark->set_name("mark1");
    bookmark->set_char_start(4);
    bookmark->set_char_end(12);
    bookmark->set_covered_text("the docs");
    bookmark->set_page_index(0);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::FormField* field = event.mutable_form_field();
    field->set_index(0);
    field->set_kind(officev1::FORM_FIELD_KIND_CHECKBOX);
    field->set_field_type("vnd.oasis.opendocument.field.FORMCHECKBOX");
    field->set_name("check1");
    field->set_checked(true);
    field->set_char_start(16);
    field->set_char_end(16);
    field->set_selected_index(-1);
    officev1::FormFieldParameter* parameter = field->add_parameters();
    parameter->set_name("Checkbox_Checked");
    parameter->set_bool_value(true);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::FormField* field = event.mutable_form_field();
    field->set_index(1);
    field->set_kind(officev1::FORM_FIELD_KIND_DROPDOWN);
    field->set_field_type("vnd.oasis.opendocument.field.FORMDROPDOWN");
    field->set_name("drop1");
    field->set_text("beta");
    field->set_selected_index(1);
    field->add_list_entries("alpha");
    field->add_list_entries("beta");
    // A fieldmark sitting inside the paragraph's own text.
    field->set_char_start(4);
    field->set_char_end(12);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));

  require_integrity(mapper, "marks");
  const docv1::Document& document = mapper.document();

  const docv1::TextItemBase* paragraph =
      find_text(document, docv1::DOC_ITEM_LABEL_TEXT);
  require(paragraph != nullptr && paragraph->text() == "See the docs now",
          "marks: paragraph folded");
  require(paragraph->hyperlink() == "https://example.test/docs",
          "marks: first hyperlink lands in the docling slot");
  // Every link, not just the first, is an inline span with its own range.
  // The link here is split by a bold boundary, so it tiles two spans.
  std::vector<std::pair<int, int>> link_spans;
  for (const docv1::InlineSpan& span : paragraph->spans()) {
    if (span.hyperlink() != "https://example.test/docs") continue;
    link_spans.emplace_back(span.range().start(), span.range().end());
  }
  require(link_spans.size() == 2 && link_spans[0].first == 4
              && link_spans[0].second == 12 && link_spans[1].first == 12
              && link_spans[1].second == 16,
          "marks: a split link tiles the whole linked range in spans");
  require(paragraph->meta().custom_fields().empty(),
          "marks: links no longer need a value map");

  const docv1::GroupItem* comments = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_COMMENT_SECTION) comments = &group;
  }
  require(comments != nullptr && comments->children_size() == 1,
          "marks: one comment in the comment section");
  require(comments->parent().ref() == "#/furniture",
          "marks: comments live in furniture");
  std::string comment_ref;
  bool comment_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    if (base.text() != "Please fix") continue;
    comment_ref = base.self_ref();
    const docv1::CommentMeta& identity = base.comment_meta();
    comment_ok = identity.author() == "Alice" && identity.initials() == "A" &&
                 identity.resolved() &&
                 identity.anchored_text() == "the docs" &&
                 identity.timestamp().seconds() == 1700000000;
  }
  require(comment_ok, "marks: comment identity is typed on the item");
  require(paragraph->comments_size() == 1
              && paragraph->comments(0).ref() == comment_ref
              && paragraph->comments(0).range().start() == 4
              && paragraph->comments(0).range().end() == 12,
          "marks: the annotated item back-links the comment over its range");

  require(document.changes_size() == 1, "marks: one tracked change recorded");
  const docv1::ChangeRecord& change = document.changes(0);
  require(change.kind() == "insert" && change.author() == "Bob"
              && change.content() == "See ",
          "marks: tracked change carries kind, author, and content");
  require(change.has_target()
              && change.target().ref() == paragraph->self_ref()
              && change.target().range().start() == 0
              && change.target().range().end() == 4,
          "marks: tracked change targets the item range it touches");

  require(document.anchors_size() == 1, "marks: one named anchor recorded");
  require(document.anchors(0).name() == "mark1"
              && document.anchors(0).target().ref() == paragraph->self_ref()
              && document.anchors(0).target().range().start() == 4
              && document.anchors(0).target().range().end() == 12,
          "marks: bookmark becomes an anchor into the item space");
  require(document.body().meta().custom_fields().count("bookmark:mark1") == 0
              && document.body().meta().custom_fields()
                     .count("tracked_change:0") == 0,
          "marks: anchors and changes leave the body custom fields");

  // Form fields live in the schema's own form subtree now.
  require(document.field_regions_size() == 1
              && document.field_regions(0).children_size() == 2,
          "marks: both form fields land in the field region");
  require(document.field_items_size() == 2, "marks: one field item per field");
  const docv1::TextItemBase* checkbox =
      find_text(document, docv1::DOC_ITEM_LABEL_CHECKBOX_SELECTED);
  require(checkbox != nullptr,
          "marks: a checked checkbox gets the selected label");
  require(checkbox->parent().ref() == "#/field_items/0",
          "marks: the value item hangs from its field item");
  const docv1::FieldItem& checkbox_field = document.field_items(0);
  require(checkbox_field.field_name() == "check1"
              && checkbox_field.parameters().empty()
              && checkbox_field.typed_parameters_size() == 1
              && checkbox_field.typed_parameters(0).name() == "Checkbox_Checked"
              && checkbox_field.typed_parameters(0).has_bool_value()
              && checkbox_field.typed_parameters(0).bool_value(),
          "marks: a field names itself and keeps its stored parameters typed");
  require(checkbox_field.meta().custom_fields().empty(),
          "marks: nothing about a form field rides a value map");
  const docv1::FieldItem& dropdown_field = document.field_items(1);
  require(dropdown_field.options_size() == 2
              && dropdown_field.options(1) == "beta"
              && dropdown_field.has_selected_index()
              && dropdown_field.selected_index() == 1,
          "marks: a choice field keeps its entries and which one is chosen");
  require(dropdown_field.has_span()
              && dropdown_field.span().ref() == paragraph->self_ref()
              && dropdown_field.span().range().start() == 4
              && dropdown_field.span().range().end() == 12,
          "marks: an in-text field resolves its span into the item space");
  require(!checkbox_field.has_span(),
          "marks: a field outside any emitted item keeps no span");
  bool dropdown_ok = false;
  for (const docv1::BaseTextItem& item : document.texts()) {
    if (item.item_case() != docv1::BaseTextItem::kFieldValue) continue;
    if (item.field_value().base().text() != "beta") continue;
    dropdown_ok = item.field_value().kind()
        == "vnd.oasis.opendocument.field.FORMDROPDOWN";
  }
  require(dropdown_ok, "marks: a field value names its own kind");
  require(document.form_items_size() == 1,
          "marks: the form carries the key-value graph");
  const docv1::GraphData& graph = document.form_items(0).graph();
  bool graph_ok = false;
  for (const docv1::GraphCell& cell : graph.cells()) {
    if (cell.label() != docv1::GRAPH_CELL_LABEL_CHECKBOX) continue;
    graph_ok = cell.item_ref().ref() == checkbox->self_ref();
  }
  require(graph_ok, "marks: a checkbox is a checkbox cell pointing at its item");

  // Every folded item still carries the collector source.
  for (const docv1::BaseTextItem& item : document.texts()) {
    const docv1::TextItemBase& base = base_of(item);
    require(base.source_size() == 1 &&
                base.source(0).collector().collector() == "libreoffice",
            "marks: items carry the libreoffice collector source");
  }
}

}  // namespace

// A cell reported beyond the declared grid (merged/irregular office
// tables do this) must keep its table_cells entry and simply have no grid
// slot — indexing the grid with it used to crash the mapper.
void verify_out_of_grid_table_cell() {
  grlibre::DoclingMapper mapper;
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentInfo* info = event.mutable_document_info();
    info->set_document_type("text");
    info->set_page_count(1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::TableData* table = event.mutable_table();
    table->set_rows(2);
    table->set_columns(2);
    officev1::TableCellData* inside = table->add_cells();
    inside->set_row(0);
    inside->set_column(0);
    inside->set_name("A1");
    inside->set_text("inside");
    officev1::TableCellData* beyond = table->add_cells();
    beyond->set_row(5);
    beyond->set_column(7);
    beyond->set_name("H6");
    beyond->set_text("beyond the grid");
    mapper.consume(event);
  }
  const docv1::Document& document = mapper.document();
  require(document.tables_size() == 1, "out-of-grid: one table mapped");
  const docv1::TableData& data = document.tables(0).data();
  require(data.table_cells_size() == 2,
          "out-of-grid: both cells stay in table_cells");
  require(data.grid_size() == 2, "out-of-grid: grid keeps declared rows");
  require(data.grid(0).cells_size() == 2,
          "out-of-grid: grid keeps declared columns");
  require(data.grid(0).cells(0).text() == "inside",
          "out-of-grid: in-grid cell placed");
  bool beyond_kept = false;
  for (const docv1::TableCell& cell : data.table_cells()) {
    if (cell.text() == "beyond the grid") beyond_kept = true;
  }
  require(beyond_kept, "out-of-grid: overflow cell text preserved");
}

// A well-linked code item must pass the integrity walk: it carries its
// reference fields inline rather than in a nested base, and the walk must
// read them instead of reporting an unset variant.
void verify_code_item_integrity() {
  docv1::Document document;
  docv1::GroupItem* body = document.mutable_body();
  body->set_self_ref("#/body");
  body->add_children()->set_ref("#/texts/0");
  document.mutable_furniture()->set_self_ref("#/furniture");
  docv1::CodeItem* code = document.add_texts()->mutable_code();
  code->set_self_ref("#/texts/0");
  code->mutable_parent()->set_ref("#/body");
  code->set_text("x = 1");
  const std::vector<std::string> errors =
      grlibre::docling_integrity_errors(document);
  for (const std::string& error : errors) {
    std::println(stderr, "integrity: {}", error);
  }
  require(errors.empty(), "code item: inline references validate cleanly");
}

// Builds one body paragraph event with the given document-absolute offset.
officev1::StreamPagesResponse paragraph_event(int index, int64_t char_offset) {
  officev1::StreamPagesResponse event;
  officev1::Paragraph* paragraph = event.mutable_paragraph();
  paragraph->set_index(index);
  paragraph->set_page_index(0);
  paragraph->set_list_level(-1);
  paragraph->set_page_number_offset(-1);
  paragraph->set_char_offset(char_offset);
  return event;
}

// Appends one run of plain body text at the running annotation offset.
officev1::TextRun* add_run(officev1::Paragraph* paragraph,
                           const std::string& text, int64_t* offset) {
  officev1::TextRun* run = paragraph->add_runs();
  run->set_text(text);
  run->set_char_offset(*offset);
  run->set_char_length(static_cast<int64_t>(text.size()));
  *offset += static_cast<int64_t>(text.size());
  return run;
}

// A field's rendered result reaches the body text as a tagged run, and a
// cross-reference field's span points at the anchor it names.
void verify_field_runs() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event = paragraph_event(0, 0);
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_style("Default Paragraph Style");
    int64_t offset = 0;
    add_run(paragraph, "Page ", &offset);
    officev1::TextRun* page_number = add_run(paragraph, "7", &offset);
    page_number->set_field_code("PageNumber");
    add_run(paragraph, " see ", &offset);
    officev1::TextRun* reference = add_run(paragraph, "Chapter 2", &offset);
    reference->set_field_code("GetReference");
    reference->set_field_target("mark1");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event = paragraph_event(1, 20);
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    int64_t offset = 20;
    add_run(paragraph, "Chapter 2 body", &offset);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Bookmark* bookmark = event.mutable_bookmark();
    bookmark->set_name("mark1");
    bookmark->set_char_start(20);
    bookmark->set_char_end(29);
    bookmark->set_covered_text("Chapter 2");
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  require_integrity(mapper, "fields");

  const docv1::Document& document = mapper.document();
  require(document.texts_size() == 2, "fields: both paragraphs folded");
  const docv1::TextItemBase& first = base_of(document.texts(0));
  require(first.text() == "Page 7 see Chapter 2",
          "fields: resolved field text is part of the body text");
  require(first.style_name() == "Default Paragraph Style",
          "fields: the paragraph style name is kept verbatim");
  const docv1::InlineSpan* page_span = nullptr;
  const docv1::InlineSpan* reference_span = nullptr;
  for (const docv1::InlineSpan& span : first.spans()) {
    if (span.field_code() == "PageNumber") page_span = &span;
    if (span.field_code() == "GetReference") reference_span = &span;
  }
  require(page_span != nullptr && page_span->range().start() == 5
              && page_span->range().end() == 6,
          "fields: the page number span covers its resolved text");
  require(reference_span != nullptr && reference_span->range().start() == 11
              && reference_span->range().end() == 20,
          "fields: the cross-reference span covers its resolved text");
  require(reference_span->has_target()
              && reference_span->target().ref()
                  == base_of(document.texts(1)).self_ref()
              && reference_span->target().range().start() == 0
              && reference_span->target().range().end() == 9,
          "fields: a cross-reference points at the anchor it names");
}

// Per-run formatting survives as inline spans, and the item keeps its
// all-or-nothing Formatting only when every run agrees.
void verify_character_spans() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentMetadata* meta = event.mutable_metadata();
    meta->set_language("en-US");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event = paragraph_event(0, 0);
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    int64_t offset = 0;
    officev1::TextRun* plain = add_run(paragraph, "water H", &offset);
    plain->set_font("Liberation Serif");
    plain->set_size_pt(12.0f);
    plain->set_language("en-US");
    officev1::TextRun* subscript = add_run(paragraph, "2", &offset);
    subscript->set_font("Liberation Serif");
    subscript->set_size_pt(12.0f);
    subscript->set_language("en-US");
    subscript->set_escapement(-33);
    // Two portions the office core split for reasons a reader never sees.
    for (const char* text : {"O ", "ist "}) {
      officev1::TextRun* tail = add_run(paragraph, text, &offset);
      tail->set_font("Liberation Serif");
      tail->set_size_pt(12.0f);
      tail->set_language("en-US");
    }
    officev1::TextRun* german = add_run(paragraph, "Wasser", &offset);
    german->set_font("Liberation Serif");
    german->set_size_pt(12.0f);
    german->set_weight(150.0f);
    german->set_color_rgb(0x336699);
    german->set_language("de-DE");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event = paragraph_event(1, 20);
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    int64_t offset = 20;
    for (const char* text : {"uni", "form"}) {
      officev1::TextRun* run = add_run(paragraph, text, &offset);
      run->set_font("Liberation Mono");
      run->set_size_pt(10.0f);
      run->set_weight(150.0f);
      run->set_escapement(33);
      run->set_monospace(true);
      run->set_small_caps(true);
    }
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  require_integrity(mapper, "spans");

  const docv1::Document& document = mapper.document();
  const docv1::TextItemBase& mixed = base_of(document.texts(0));
  require(!mixed.has_formatting(),
          "spans: mixed runs leave item formatting unset");
  require(mixed.spans_size() == 4, "spans: one span per formatting run");
  require(mixed.spans(2).range().start() == 8
              && mixed.spans(2).range().end() == 14,
          "spans: adjacent runs agreeing on everything coalesce");
  require(mixed.spans(0).font_family() == "Liberation Serif"
              && mixed.spans(0).font_size_pt() == 12.0,
          "spans: font family and size reach the span");
  require(mixed.spans(0).language().empty(),
          "spans: a run in the document language carries no language");
  require(mixed.spans(1).formatting().script() == docv1::SCRIPT_SUB
              && mixed.spans(1).range().start() == 7
              && mixed.spans(1).range().end() == 8,
          "spans: negative escapement is a subscript run");
  require(mixed.spans(3).formatting().bold()
              && mixed.spans(3).color() == "#336699"
              && mixed.spans(3).language() == "de-DE",
          "spans: bold, color, and a differing language reach the span");

  const docv1::TextItemBase& uniform = base_of(document.texts(1));
  require(uniform.formatting().bold()
              && uniform.formatting().script() == docv1::SCRIPT_SUPER
              && uniform.formatting().monospace()
              && uniform.formatting().small_caps(),
          "spans: a uniform item keeps item-level formatting and script");
  require(uniform.spans_size() == 1
              && uniform.spans(0).range().start() == 0
              && uniform.spans(0).range().end() == 7,
          "spans: uniform runs coalesce into one span over the whole item");
}

// Spreadsheet cells carry typed values, their format code, column widths,
// and grid provenance instead of a string-keyed side map.
void verify_typed_cells() {
  grlibre::DoclingMapper mapper;
  {
    officev1::StreamPagesResponse event = info_event("spreadsheet", 1, 20000);
    for (auto& rect : *event.mutable_document_info()->mutable_page_rects()) {
      rect.set_x_twips(0);
      rect.set_y_twips(0);
    }
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Sheet* sheet = event.mutable_sheet();
    sheet->set_index(0);
    sheet->set_name("Ledger");
    sheet->set_visible(true);
    sheet->set_tab_color_rgb(-1);
    sheet->set_used_end_row(0);
    sheet->set_used_end_column(9);
    sheet->add_column_widths_twips(1280);
    sheet->add_column_widths_twips(2560);
    for (int column = 2; column <= 9; column++) {
      sheet->add_column_widths_twips(1280);
    }
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetRow* row = event.mutable_sheet_row();
    row->set_sheet_index(0);
    row->set_row(0);
    officev1::SheetCell* flag = row->add_cells();
    flag->set_column(0);
    flag->set_type(officev1::SHEET_CELL_TYPE_VALUE);
    flag->set_number(1);
    flag->set_display("TRUE");
    flag->set_is_boolean(true);
    flag->set_number_format_string("BOOLEAN");
    officev1::SheetCell* when = row->add_cells();
    when->set_column(1);
    when->set_type(officev1::SHEET_CELL_TYPE_VALUE);
    when->set_number(45000);
    when->set_display("2023-03-15");
    when->set_is_datetime(true);
    when->mutable_datetime()->set_year(2023);
    when->mutable_datetime()->set_month(3);
    when->mutable_datetime()->set_day(15);
    when->set_number_format_string("YYYY-MM-DD");
    officev1::SheetCell* broken = row->add_cells();
    broken->set_column(2);
    broken->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    broken->set_formula("=1/0");
    broken->set_display("#DIV/0!");
    broken->set_error_code(532);
    officev1::SheetCell* money = row->add_cells();
    money->set_column(3);
    money->set_type(officev1::SHEET_CELL_TYPE_VALUE);
    money->set_number(12.5);
    money->set_display("$12.50");
    money->set_number_format_string("$#,##0.00");
    // Formula cells whose cached result is a date and a flag: the wire
    // carries the formula and the typed result side by side.
    officev1::SheetCell* due = row->add_cells();
    due->set_column(4);
    due->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    due->set_formula("=B1+30");
    due->set_number(45030);
    due->set_display("2023-04-14");
    due->set_is_datetime(true);
    due->mutable_datetime()->set_year(2023);
    due->mutable_datetime()->set_month(4);
    due->mutable_datetime()->set_day(14);
    due->set_number_format_string("YYYY-MM-DD");
    officev1::SheetCell* overdue = row->add_cells();
    overdue->set_column(5);
    overdue->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    overdue->set_formula("=E1<TODAY()");
    overdue->set_number(1);
    overdue->set_display("TRUE");
    overdue->set_is_boolean(true);
    overdue->set_number_format_string("BOOLEAN");
    // A numeric result the display rounds: the exact double must survive.
    officev1::SheetCell* total = row->add_cells();
    total->set_column(6);
    total->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    total->set_formula("=SUM(A1:A9)");
    total->set_number(1234.5678);
    total->set_formula_result(officev1::SHEET_CELL_TYPE_VALUE);
    total->set_display("1,235");
    total->set_number_format_string("#,##0");
    // A formula that yields zero is a number, not an absent value.
    officev1::SheetCell* zero = row->add_cells();
    zero->set_column(7);
    zero->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    zero->set_formula("=A1-A1");
    zero->set_number(0);
    zero->set_formula_result(officev1::SHEET_CELL_TYPE_VALUE);
    zero->set_display("0");
    // A formula that yields text: no number is claimed for it.
    officev1::SheetCell* label = row->add_cells();
    label->set_column(8);
    label->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    label->set_formula("=\"x\"&\"y\"");
    label->set_formula_result(officev1::SHEET_CELL_TYPE_TEXT);
    label->set_display("xy");
    // A worker that predates formula_result: no result is known, so the
    // formula stays on the legacy arm rather than claiming a number.
    officev1::SheetCell* legacy = row->add_cells();
    legacy->set_column(9);
    legacy->set_type(officev1::SHEET_CELL_TYPE_FORMULA);
    legacy->set_formula("=A1*2");
    legacy->set_number(2);
    legacy->set_display("2");
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  require_integrity(mapper, "cells");

  const docv1::Document& document = mapper.document();
  require(document.tables_size() == 1, "cells: one table for the sheet");
  const docv1::TableData& data = document.tables(0).data();
  require(data.columns_size() == 10
              && data.columns(0).name() == "A"
              && data.columns(1).name() == "B"
              && data.columns(1).width() == 2560.0,
          "cells: column widths become a column schema");
  require(data.table_cells_size() == 10, "cells: every cell mapped");
  require(data.table_cells(0).value().boolean()
              && data.table_cells(0).value().number_format() == "BOOLEAN",
          "cells: a logical format makes a boolean value");
  require(data.table_cells(1).value().datetime().year() == 2023
              && data.table_cells(1).value().datetime().month() == 3
              && data.table_cells(1).value().datetime().day() == 15
              && data.table_cells(1).text() == "2023-03-15",
          "cells: a date format resolves to a civil date, text stays display");
  require(data.table_cells(2).value().error() == "#DIV/0!",
          "cells: a failed formula reports its error literal");
  require(data.table_cells(2).value().formula_source() == "=1/0",
          "cells: a failed formula keeps its source beside the error");
  require(data.table_cells(4).value().has_datetime()
              && data.table_cells(4).value().datetime().year() == 2023
              && data.table_cells(4).value().datetime().month() == 4
              && data.table_cells(4).value().datetime().day() == 14
              && data.table_cells(4).value().formula_source() == "=B1+30",
          "cells: a formula that yields a date keeps the date and its source");
  require(data.table_cells(5).value().has_boolean()
              && data.table_cells(5).value().boolean()
              && data.table_cells(5).value().formula_source() == "=E1<TODAY()",
          "cells: a formula that yields a flag keeps the flag and its source");
  require(data.table_cells(6).value().has_number()
              && data.table_cells(6).value().number() == 1234.5678
              && data.table_cells(6).value().formula_source() == "=SUM(A1:A9)"
              && data.table_cells(6).value().number_format() == "#,##0"
              && data.table_cells(6).text() == "1,235",
          "cells: a formula keeps its exact result, not just the rounded "
          "display");
  require(data.table_cells(7).value().has_number()
              && data.table_cells(7).value().number() == 0.0
              && data.table_cells(7).value().formula_source() == "=A1-A1",
          "cells: a formula that yields zero is the number zero");
  require(data.table_cells(8).value().kind_case()
                  == docv1::CellValue::KIND_NOT_SET
              && data.table_cells(8).value().formula_source() == "=\"x\"&\"y\""
              && data.table_cells(8).text() == "xy",
          "cells: a formula that yields text claims no number and keeps its "
          "source");
  require(data.table_cells(9).value().formula() == "=A1*2"
              && !data.table_cells(9).value().has_formula_source(),
          "cells: a formula with no stated result stays on the legacy arm");
  require(data.table_cells(3).value().number() == 12.5
              && data.table_cells(3).value().number_format() == "$#,##0.00",
          "cells: a formatted number keeps both value and format");
  require(data.row_prov_size() == 1
              && data.row_prov(0).grid().row() == 0
              && data.row_prov(0).grid().sheet() == "Ledger",
          "cells: each used row is located in the sheet grid");
}

// A deck's pictures and table shapes reach the document under their slide.
void verify_slide_content() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("presentation", 1, 21600));
  {
    officev1::StreamPagesResponse event;
    officev1::Slide* slide = event.mutable_slide();
    slide->set_index(0);
    slide->set_name("Slide 1");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SlideShape* shape = event.mutable_slide_shape();
    shape->set_slide_index(0);
    shape->set_shape_type("com.sun.star.drawing.TableShape");
    shape->mutable_position()->set_x(1000);
    shape->mutable_position()->set_y(2000);
    shape->set_width_twips(8000);
    shape->set_height_twips(3000);
    officev1::TableData* table = shape->mutable_table();
    table->set_index(-1);
    table->set_page_index(-1);
    table->set_rows(2);
    table->set_columns(2);
    const char* names[] = {"A1", "B1", "A2", "B2"};
    for (int i = 0; i < 4; i++) {
      officev1::TableCellData* cell = table->add_cells();
      cell->set_row(i / 2);
      cell->set_column(i % 2);
      cell->set_name(names[i]);
      cell->set_text(std::string("slide ") + names[i]);
      cell->set_row_span(1);
      cell->set_column_span(1);
    }
    table->mutable_cells(0)->set_column_span(2);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedImage* image = event.mutable_embedded_image();
    image->set_index(0);
    image->set_page_index(0);
    image->set_name("Picture 1");
    image->set_description("A bar chart of quarterly revenue");
    image->set_mime_type("image/jpeg");
    image->set_data("jpegbytes");
    image->mutable_anchor()->set_x(4000);
    image->mutable_anchor()->set_y(5000);
    image->set_width_twips(3000);
    image->set_height_twips(2000);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  require_integrity(mapper, "slides");

  const docv1::Document& document = mapper.document();
  const docv1::GroupItem* slide = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_SLIDE) slide = &group;
  }
  require(slide != nullptr, "slides: the slide group exists");
  require(document.tables_size() == 1
              && document.tables(0).parent().ref() == slide->self_ref(),
          "slides: a table shape becomes a table under its slide");
  const docv1::TableData& data = document.tables(0).data();
  require(data.table_cells_size() == 4
              && data.table_cells(0).col_span() == 2
              && data.table_cells(0).text() == "slide A1",
          "slides: slide table cells keep their text and spans");
  require(document.pictures_size() == 1
              && document.pictures(0).parent().ref() == slide->self_ref(),
          "slides: a slide picture lands under its slide");
  const docv1::PictureItem& picture = document.pictures(0);
  require(picture.image().mimetype() == "image/jpeg"
              && !picture.image().data().empty()
              && picture.image().uri().empty(),
          "slides: slide pictures carry their bytes in ImageRef.data");
  require(picture.meta().description().text()
              == "A bar chart of quarterly revenue",
          "slides: alt text becomes the picture description");
  require(picture.prov_size() == 1 && picture.prov(0).bbox().l() == 4000.0,
          "slides: slide geometry is already page-local");
}

// Pages declare their coordinate unit, and a page image reports the
// encoding the request actually asked for.
void verify_page_units_and_format() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::PageImage* image = event.mutable_page_image();
    image->set_index(0);
    image->set_width_px(816);
    image->set_height_px(1056);
    image->set_dpi(96);
    image->set_png("webpbytes");
    image->set_format(officev1::PAGE_IMAGE_FORMAT_WEBP);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();
  const docv1::PageItem& page = document.pages().at(1);
  require(page.unit() == "twip", "pages: the coordinate unit is declared");
  require(page.image().mimetype() == "image/webp"
              && !page.image().data().empty() && page.image().uri().empty(),
          "pages: the page image reports the encoding it carries");
}

// A page rectangle names the page it lays out. With the middle sheet left
// out of the pages, the last sheet's rectangle and image both say page
// index 2, and the Document puts that sheet's size, image, and table on
// page 3. A stream from a server that predates PageRect.page_index is
// read by position.
void verify_page_rects_name_their_page() {
  grlibre::DoclingMapper mapper;
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentInfo* info = event.mutable_document_info();
    info->set_document_id("book");
    info->set_source_format("fods");
    info->set_document_type("spreadsheet");
    info->set_page_count(2);
    officev1::PageRect* first = info->add_page_rects();
    first->set_width_twips(4000);
    first->set_height_twips(3000);
    first->set_page_index(0);
    officev1::PageRect* last = info->add_page_rects();
    last->set_width_twips(9000);
    last->set_height_twips(7000);
    last->set_page_index(2);
    mapper.consume(event);
  }
  for (int index : {0, 2}) {
    officev1::StreamPagesResponse event;
    officev1::PageImage* image = event.mutable_page_image();
    image->set_index(index);
    image->set_width_px(100);
    image->set_height_px(80);
    image->set_dpi(96);
    image->set_png("png" + std::to_string(index));
    image->set_format(officev1::PAGE_IMAGE_FORMAT_PNG);
    mapper.consume(event);
  }
  for (int index : {0, 1, 2}) {
    officev1::StreamPagesResponse event;
    officev1::Sheet* sheet = event.mutable_sheet();
    sheet->set_index(index);
    sheet->set_name("S" + std::to_string(index));
    sheet->set_visible(index != 1);
    sheet->set_tab_color_rgb(-1);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();
  require(document.pages().contains(1) && document.pages().contains(3),
          "page index: the painted sheets are pages 1 and 3");
  require(document.pages().at(3).size().width() == 9000.0
              && document.pages().at(3).size().height() == 7000.0,
          "page index: page 3 has the last sheet's size");
  require(!document.pages().at(3).image().data().empty(),
          "page index: page 3 has the last sheet's image");
  require(!document.pages().contains(2)
              || (document.pages().at(2).image().data().empty()
                  && document.pages().at(2).size().width() == 0.0),
          "page index: the unpainted sheet borrowed no size and no image");
  require(document.tables_size() == 3
              && document.tables(2).prov(0).page_no() == 3,
          "page index: the last sheet's table is on page 3");

  grlibre::DoclingMapper legacy;
  legacy.consume(info_event("text", 2, 15840));
  legacy.consume(status_event(""));
  require(legacy.document().pages().contains(1)
              && legacy.document().pages().contains(2)
              && legacy.document().pages().at(2).size().height() == 15840.0,
          "page index: rectangles without an index are read by position");
}

// The page style each page carries lands on that page and resolves into
// the style catalogue, which streams in after the page images do.
void verify_per_page_style() {
  auto page_event = [](int index, const std::string& style) {
    officev1::StreamPagesResponse event;
    officev1::PageImage* image = event.mutable_page_image();
    image->set_index(index);
    image->set_width_px(816);
    image->set_height_px(1056);
    image->set_dpi(96);
    image->set_png("pngbytes");
    image->set_format(officev1::PAGE_IMAGE_FORMAT_PNG);
    image->set_page_style(style);
    return event;
  };
  auto style_event = [](const std::string& name) {
    officev1::StreamPagesResponse event;
    officev1::PageStyleInfo* style = event.mutable_page_style();
    style->set_name(name);
    style->set_width_twips(11906);
    style->set_height_twips(16838);
    style->set_columns(1);
    return event;
  };

  {
    // Two pages, two styles, both declared: each page names its own.
    grlibre::DoclingMapper mapper;
    mapper.consume(info_event("text", 3, 15840));
    mapper.consume(page_event(0, "First Page"));
    mapper.consume(page_event(1, "Standard"));
    // A page the office core named nothing for stays unnamed rather than
    // inheriting its neighbour.
    mapper.consume(page_event(2, ""));
    mapper.consume(style_event("First Page"));
    mapper.consume(style_event("Standard"));
    mapper.consume(status_event(""));
    require_integrity(mapper, "page styles");
    const docv1::Document& document = mapper.document();
    require(document.pages().at(1).style_name() == "First Page",
            "page styles: the first page names the style in force on it");
    require(document.pages().at(2).style_name() == "Standard",
            "page styles: the style change lands on the page it starts");
    require(!document.pages().at(3).has_style_name(),
            "page styles: an unnamed page stays unnamed");
    for (int page = 1; page <= 2; page++) {
      bool declared = false;
      for (const docv1::PageStyle& style : document.page_styles()) {
        if (style.name() == document.pages().at(page).style_name()) {
          declared = true;
        }
      }
      require(declared, "page styles: page " + std::to_string(page)
                            + " resolves into the catalogue");
    }
    require(mapper.warnings().empty(),
            "page styles: a resolved catalogue warns about nothing");
  }
  {
    // A name the catalogue does not declare is kept, because it is still
    // what the layout reported, and the divergence is named in a warning.
    grlibre::DoclingMapper mapper;
    mapper.consume(info_event("text", 1, 15840));
    mapper.consume(page_event(0, "Envelope"));
    mapper.consume(style_event("Standard"));
    mapper.consume(status_event(""));
    const docv1::Document& document = mapper.document();
    require(document.pages().at(1).style_name() == "Envelope",
            "page styles: an undeclared name is kept, not dropped");
    require(mapper.warnings().size() == 1
                && mapper.warnings()[0].contains("Envelope")
                && mapper.warnings()[0].contains("does not declare"),
            "page styles: an undeclared name is reported once");
    require(document.warnings_size() == 1
                && document.warnings(0).message().contains("Envelope"),
            "page styles: the mapper's own warning is on Document.warnings");
  }
  {
    // Without the catalogue there is nothing to resolve against, so the
    // name rides through unchecked and unremarked.
    grlibre::DoclingMapper mapper;
    mapper.consume(info_event("text", 1, 15840));
    mapper.consume(page_event(0, "Envelope"));
    mapper.consume(status_event(""));
    require(mapper.document().pages().at(1).style_name() == "Envelope",
            "page styles: no catalogue still keeps the name");
    require(mapper.warnings().empty(),
            "page styles: no catalogue means no divergence to report");
  }
}

// The document's own properties reach the schema's metadata slot.
void verify_document_meta() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentMetadata* meta = event.mutable_metadata();
    meta->set_title("Quarterly Report");
    meta->set_author("Alice Adams");
    meta->set_language("en-US");
    meta->set_generator("LibreOffice/25.2");
    meta->set_created_epoch_ms(1678838400000);
    meta->set_modified_epoch_ms(1678924800000);
    meta->add_keywords("finance");
    meta->add_keywords("quarterly");
    meta->set_subject("Numbers");
    meta->set_modified_by("Bob Brown");
    meta->set_printed_epoch_ms(1679011200000);
    meta->set_printed_by("Front Desk");
    meta->set_template_name("Report.ott");
    meta->set_editing_cycles(7);
    meta->set_editing_duration_seconds(5400);
    (*meta->mutable_statistics())["WordCount"] = 1234;
    (*meta->mutable_statistics())["PageCount"] = 12;
    (*meta->mutable_statistics())["LineCount"] = 99;
    (*meta->mutable_statistics())["NonWhitespaceCharacterCount"] = 5600;
    meta->set_description("Board pack, final");
    meta->set_category("Board papers");
    officev1::UserProperty* owner = meta->add_user_properties();
    owner->set_name("Owner");
    owner->set_text("Finance");
    officev1::UserProperty* reviewed = meta->add_user_properties();
    reviewed->set_name("Reviewed");
    reviewed->set_flag(true);
    officev1::UserProperty* due = meta->add_user_properties();
    due->set_name("Due");
    due->set_epoch_ms(1679011200000);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::DocumentMeta& meta = mapper.document().source_meta();
  require(meta.title() == "Quarterly Report"
              && meta.authors_size() == 1
              && meta.authors(0) == "Alice Adams",
          "meta: title and author land in the metadata slot");
  require(meta.created().seconds() == 1678838400
              && meta.modified().seconds() == 1678924800,
          "meta: timestamps become typed instants");
  require(meta.language() == "en-US" && meta.generator() == "LibreOffice/25.2",
          "meta: language and generator are kept");
  require(meta.keywords_size() == 2
              && mapper.document().body().meta().keywords().values_size() == 2,
          "meta: keywords reach both the metadata slot and the body keywords");
  require(meta.subject() == "Numbers" && meta.modified_by() == "Bob Brown"
              && meta.printer() == "Front Desk"
              && meta.template_() == "Report.ott"
              && meta.printed().seconds() == 1679011200,
          "meta: the property block is typed, not a value map");
  require(meta.editing_cycles() == 7
              && meta.editing_duration_seconds() == 5400,
          "meta: editing history is typed");
  require(meta.statistics().words() == 1234
              && meta.statistics().pages() == 12,
          "meta: the statistics the schema counts are typed by name");
  require(meta.statistics().characters() == 5600,
          "meta: a character count without whitespace fills the counter when "
          "the count with whitespace is absent");
  require(meta.user_properties_size() == 5
              && meta.user_properties(0).text() == "Finance"
              && meta.user_properties(1).boolean()
              && meta.user_properties(2).instant().seconds() == 1679011200,
          "meta: user properties keep the type the source stored");
  require(meta.user_properties(3).name() == "description"
              && meta.user_properties(3).text() == "Board pack, final",
          "meta: the description rides as a text property");
  require(meta.user_properties(4).name() == "category"
              && meta.user_properties(4).text() == "Board papers",
          "meta: the category rides as a text property");
  require(mapper.document().body().meta().custom_fields().empty(),
          "meta: nothing about the document rides a value map");
}

// The declarations a document makes about its own layout and workbook, and
// the identity of the objects it embeds, are typed beside the document.
void verify_typed_declarations() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::PageStyleInfo* style = event.mutable_page_style();
    style->set_name("Standard");
    style->set_width_twips(11906);
    style->set_height_twips(16838);
    style->set_margin_left_twips(1134);
    style->set_margin_right_twips(1135);
    style->set_margin_top_twips(1136);
    style->set_margin_bottom_twips(1137);
    style->set_columns(2);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::DocumentIndex* index = event.mutable_document_index();
    index->set_type("com.sun.star.text.ContentIndex");
    index->set_title("Table of Contents");
    officev1::TextRun* run = index->add_runs();
    run->set_text("Chapter 1");
    run->set_char_offset(-1);
    run->set_char_length(9);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Footnote* note = event.mutable_footnote();
    note->set_endnote(true);
    note->set_label("i");
    note->set_page_index(0);
    officev1::TextRun* run = note->add_runs();
    run->set_text("An endnote.");
    run->set_char_offset(-1);
    run->set_char_length(11);
    mapper.consume(event);
  }
  {
    // A name defined as a formula resolves to no rectangle at all.
    officev1::StreamPagesResponse event;
    officev1::SheetNamedRange* range = event.mutable_sheet_named_range();
    range->set_name("Total");
    range->set_content("=SUM($Data.$A$1:$A$9)");
    range->set_sheet_index(-1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_OLE_OTHER);
    object->set_name("Object 1");
    object->set_clsid("00020906-0000-0000-C000-000000000046");
    object->set_page_index(0);
    object->set_replacement_mime_type("image/png");
    object->set_replacement_image("pngbytes");
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  require_integrity(mapper, "declarations");

  const docv1::Document& document = mapper.document();
  require(document.page_styles_size() == 1
              && document.page_styles(0).name() == "Standard"
              && document.page_styles(0).size().width() == 11906.0
              && document.page_styles(0).margins().left() == 1134.0
              && document.page_styles(0).margins().bottom() == 1137.0
              && document.page_styles(0).columns() == 2,
          "declarations: a page style is a typed declaration");
  require(document.body().meta().custom_fields().count("page_style:Standard")
              == 0,
          "declarations: page styles leave the body custom fields");
  const docv1::TextItemBase* index =
      find_text(document, docv1::DOC_ITEM_LABEL_DOCUMENT_INDEX);
  require(index != nullptr
              && index->index_meta().service()
                  == "com.sun.star.text.ContentIndex"
              && index->index_meta().title() == "Table of Contents",
          "declarations: an index names its own kind");
  const docv1::TextItemBase* note =
      find_text(document, docv1::DOC_ITEM_LABEL_FOOTNOTE);
  require(note != nullptr && note->footnote_meta().endnote()
              && note->footnote_meta().label() == "i",
          "declarations: an endnote says so in a typed field");
  require(document.attachments_size() == 1
              && document.attachments(0).class_id()
                  == "00020906-0000-0000-C000-000000000046"
              && document.attachments(0).name() == "Object 1"
              && document.attachments(0).kind() == "ole_other"
              && document.attachments(0).item_ref() == "#/pictures/0",
          "declarations: an embedded object is a registered attachment");
  require(document.pictures(0).meta().custom_fields().count("clsid") == 0,
          "declarations: the class id leaves the picture custom fields");
  require(document.named_ranges_size() == 1
              && !document.named_ranges(0).has_range()
              && document.named_ranges(0).expression()
                  == "=SUM($Data.$A$1:$A$9)",
          "declarations: a formula-defined name keeps its expression");
}

// Character styling the office model exposes per run: the named character
// style, the highlight behind it, and the overline above it.
void verify_run_styling() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event = paragraph_event(0, 0);
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    int64_t offset = 0;
    officev1::TextRun* plain = add_run(paragraph, "plain ", &offset);
    plain->set_highlight_rgb(-1);
    officev1::TextRun* marked = add_run(paragraph, "marked", &offset);
    marked->set_char_style("Emphasis");
    marked->set_highlight_rgb(0xffff00);
    marked->set_overline(true);
    marked->set_highlight_rgb(0xffff00);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::TextItemBase& base = base_of(mapper.document().texts(0));
  require(base.spans_size() == 1,
          "styling: only the run that says something gets a span");
  require(base.spans(0).style_name() == "Emphasis"
              && base.spans(0).highlight_color() == "#ffff00"
              && base.spans(0).formatting().overline(),
          "styling: character style, highlight, and overline reach the span");
  require(base.spans(0).range().start() == 6
              && base.spans(0).range().end() == 12,
          "styling: the span covers exactly its run");
}

// What the worker reads about where an item lives reaches the Document. An
// image, an embedded object, a text frame and a shape anchored in a page
// header or footer repeat on every page of that style: they are furniture,
// filed under #/furniture, never body content at the first page's caret.
// The same kinds anchored in the body stay body. A paragraph that restarts
// page numbering labels its page and the pages after it with the printed
// numbers; pages before the restart keep no label.
void verify_header_footer_items_and_page_labels() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 4, 15840));
  for (bool header : {true, false}) {
    const std::string where = header ? "Header" : "Body";
    {
      officev1::StreamPagesResponse event;
      officev1::EmbeddedImage* image = event.mutable_embedded_image();
      image->set_name(where + "Logo");
      image->set_page_index(0);
      image->set_mime_type("image/png");
      image->set_data("PNG");
      image->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::EmbeddedObject* object = event.mutable_embedded_object();
      object->set_kind(officev1::EMBEDDED_OBJECT_KIND_FORMULA);
      object->set_name(where + "Formula");
      object->set_formula(where + " formula");
      object->set_page_index(0);
      object->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::TextFrame* frame = event.mutable_text_frame();
      frame->set_name(where + "Frame");
      frame->set_page_index(0);
      officev1::TextRun* run = frame->add_runs();
      run->set_text(where + " frame text");
      frame->set_in_header_footer(header);
      mapper.consume(event);
    }
    {
      officev1::StreamPagesResponse event;
      officev1::Shape* shape = event.mutable_shape();
      shape->set_name(where + "Shape");
      shape->set_page_index(0);
      officev1::TextRun* run = shape->add_runs();
      run->set_text(where + " shape text");
      shape->set_in_header_footer(header);
      mapper.consume(event);
    }
  }
  // Pages 1 and 2 (indexes 0, 1) number as printed by ordinal; a paragraph
  // on index 2 restarts numbering at 10, so the last two pages print 10, 11.
  for (int page : {0, 2}) {
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_index(page);
    paragraph->set_page_index(page);
    paragraph->set_page_number_offset(page == 2 ? 10 : -1);
    add_run(paragraph, "page " + std::to_string(page), page * 10);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();

  auto layer_of_picture = [&](const std::string& name) {
    for (const docv1::PictureItem& picture : document.pictures()) {
      if (picture.shape().name() == name) {
        return std::pair(picture.content_layer(), picture.parent().ref());
      }
    }
    return std::pair(docv1::CONTENT_LAYER_UNSPECIFIED, std::string("missing"));
  };
  auto layer_of_text = [&](const std::string& text) {
    for (const docv1::BaseTextItem& item : document.texts()) {
      const docv1::TextItemBase& base = base_of(item);
      if (base.text() == text) {
        return std::pair(base.content_layer(), base.parent().ref());
      }
    }
    return std::pair(docv1::CONTENT_LAYER_UNSPECIFIED, std::string("missing"));
  };
  auto group_of = [&](const std::string& ref) -> const docv1::GroupItem* {
    for (const docv1::GroupItem& group : document.groups()) {
      if (group.self_ref() == ref) return &group;
    }
    return nullptr;
  };

  for (bool header : {true, false}) {
    const std::string where = header ? "Header" : "Body";
    const docv1::ContentLayer layer =
        header ? docv1::CONTENT_LAYER_FURNITURE : docv1::CONTENT_LAYER_BODY;
    const std::string root = header ? "#/furniture" : "#/body";

    auto [image_layer, image_parent] = layer_of_picture(where + "Logo");
    require(image_layer == layer && image_parent == root,
            where + " image: layer " + std::to_string(image_layer)
                + " under " + image_parent);
    auto [formula_layer, formula_parent] = layer_of_text(where + " formula");
    require(formula_layer == layer && formula_parent == root,
            where + " formula: layer " + std::to_string(formula_layer)
                + " under " + formula_parent);
    for (const std::string& text :
         {where + " frame text", where + " shape text"}) {
      auto [text_layer, text_parent] = layer_of_text(text);
      const docv1::GroupItem* group = group_of(text_parent);
      require(text_layer == layer && group != nullptr &&
                  group->content_layer() == layer &&
                  group->parent().ref() == root,
              text + ": layer " + std::to_string(text_layer) + " in group "
                  + text_parent + " under "
                  + (group == nullptr ? std::string("none")
                                      : group->parent().ref()));
    }
  }

  const auto& pages = document.pages();
  require(pages.contains(1) && !pages.at(1).has_page_label() &&
              pages.contains(2) && !pages.at(2).has_page_label(),
          "pages before the restart keep no printed label");
  require(pages.contains(3) && pages.at(3).page_label() == "10" &&
              pages.contains(4) && pages.at(4).page_label() == "11",
          "the restart page and the page after it print 10 and 11, got "
              + (pages.contains(3) ? pages.at(3).page_label() : "none") + ", "
              + (pages.contains(4) ? pages.at(4).page_label() : "none"));
}

// One embedded chart object of the given kind, with categories and series
// (label, y values, x values, sizes), its tabular projection laid out the
// way the worker lays it out: a label row on top, categories down the
// first column, then one column per series y value list, or for scatter
// and bubble charts an x, a y and (bubble) a size column per series.
officev1::StreamPagesResponse chart_event(
    officev1::EmbeddedChartKind kind, const std::vector<std::string>& categories,
    const std::vector<std::tuple<std::string, std::vector<double>,
                                 std::vector<double>, std::vector<double>>>&
        series,
    const std::vector<std::vector<std::string>>& grid) {
  officev1::StreamPagesResponse event;
  officev1::EmbeddedObject* object = event.mutable_embedded_object();
  object->set_kind(officev1::EMBEDDED_OBJECT_KIND_CHART);
  object->set_page_index(0);
  object->set_width_twips(5000);
  object->set_height_twips(3000);
  officev1::EmbeddedChart* chart = object->mutable_chart();
  chart->set_kind(kind);
  chart->set_title("Growth");
  for (const std::string& category : categories) chart->add_categories(category);
  for (const auto& [label, y, x, sizes] : series) {
    officev1::EmbeddedChartSeries* out = chart->add_series();
    out->set_label(label);
    for (double value : y) out->add_values_y(value);
    for (double value : x) out->add_values_x(value);
    for (double value : sizes) out->add_sizes(value);
  }
  officev1::TableData* tabular = chart->mutable_tabular();
  tabular->set_rows(static_cast<int32_t>(grid.size()));
  tabular->set_columns(grid.empty() ? 0 : static_cast<int32_t>(grid[0].size()));
  for (size_t row = 0; row < grid.size(); row++) {
    for (size_t column = 0; column < grid[row].size(); column++) {
      officev1::TableCellData* cell = tabular->add_cells();
      cell->set_row(static_cast<int32_t>(row));
      cell->set_column(static_cast<int32_t>(column));
      cell->set_text(grid[row][column]);
    }
  }
  return event;
}

// A chart keeps every series on its way into the Document. A column chart
// with three series becomes three bar annotations in series order, a pie
// with two series two pie annotations, and a scatter chart with two series
// two scatter annotations rather than one merged point list; bubble sizes
// ride ChartPoint.size. The tabular projection carries every value as a
// typed number beside its text, with the label row and the category column
// marked as headers, so a series name is one header cell away and no value
// is held only as rounded text.
void verify_chart_series_kept() {
  using Series = std::tuple<std::string, std::vector<double>,
                            std::vector<double>, std::vector<double>>;
  grlibre::DoclingMapper mapper;
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_COLUMN, {"Q1", "Q2"},
      {Series{"2023", {1234567.89, 2.5}, {}, {}},
       Series{"2024", {3.0, 4.0}, {}, {}},
       Series{"2025", {5.0, 6.0}, {}, {}}},
      {{"", "2023", "2024", "2025"},
       {"Q1", "1234567.89", "3", "5"},
       {"Q2", "2.5", "4", "6"}}));
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_PIE, {"A", "B"},
      {Series{"left", {1.0, 2.0}, {}, {}}, Series{"right", {3.0, 4.0}, {}, {}}},
      {{"", "left", "right"}, {"A", "1", "3"}, {"B", "2", "4"}}));
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_SCATTER, {},
      {Series{"low", {1.0, 2.0}, {10.0, 20.0}, {}},
       Series{"high", {7.0, 8.0}, {30.0, 40.0}, {}}},
      {{"", "low (x)", "low (y)", "high (x)", "high (y)"},
       {"1", "10", "1", "30", "7"},
       {"2", "20", "2", "40", "8"}}));
  mapper.consume(chart_event(
      officev1::EMBEDDED_CHART_KIND_BUBBLE, {},
      {Series{"bubbles", {1.0, 2.0}, {10.0, 20.0}, {0.5, 1.5}}},
      {{"", "bubbles (x)", "bubbles (y)", "bubbles (size)"},
       {"1", "10", "1", "0.5"},
       {"2", "20", "2", "1.5"}}));
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();
  require(document.pictures_size() == 4, "four charts, four pictures");

  auto annotations_of = [&](int picture) -> const auto& {
    return document.pictures(picture).annotations();
  };

  // Column chart: three series, three bar annotations, in order.
  {
    std::vector<const docv1::PictureBarChartData*> bars;
    const docv1::PictureTabularChartData* tabular = nullptr;
    for (const auto& annotation : annotations_of(0)) {
      if (annotation.has_bar_chart()) bars.push_back(&annotation.bar_chart());
      if (annotation.has_tabular_chart()) tabular = &annotation.tabular_chart();
    }
    require(bars.size() == 3,
            "every series of a column chart keeps a bar annotation, got "
                + std::to_string(bars.size()));
    require(bars[0]->bars(0).values() == 1234567.89 &&
                bars[1]->bars(1).values() == 4.0 &&
                bars[2]->bars(0).label() == "Q1" &&
                bars[2]->bars(1).values() == 6.0,
            "each bar annotation holds its own series' values");
    require(tabular != nullptr, "the tabular projection is attached");
    bool exact = false;
    bool headers = false;
    bool categories = false;
    for (const docv1::TableCell& cell : tabular->chart_data().table_cells()) {
      const int row = cell.start_row_offset_idx();
      const int column = cell.start_col_offset_idx();
      if (row == 1 && column == 1) {
        exact = cell.has_value() && cell.value().has_number() &&
                cell.value().number() == 1234567.89 &&
                cell.text() == "1234567.89";
      }
      if (row == 0 && column == 3) {
        headers = cell.column_header() && cell.text() == "2025";
      }
      if (row == 2 && column == 0) {
        categories = cell.row_header() && cell.text() == "Q2" &&
                     !cell.has_value();
      }
    }
    require(exact, "a tabular value cell carries the exact typed number");
    require(headers, "the label row is a column header naming the series");
    require(categories, "the category column is a row header, untyped");
  }
  // Pie: two series, two pie annotations.
  {
    int pies = 0;
    double right_b = 0;
    for (const auto& annotation : annotations_of(1)) {
      if (!annotation.has_pie_chart()) continue;
      pies++;
      if (pies == 2) right_b = annotation.pie_chart().slices(1).value();
    }
    require(pies == 2 && right_b == 4.0,
            "every series of a pie chart keeps a pie annotation");
  }
  // Scatter: two series, two annotations, points not merged.
  {
    std::vector<const docv1::PictureScatterChartData*> scatters;
    for (const auto& annotation : annotations_of(2)) {
      if (annotation.has_scatter_chart()) {
        scatters.push_back(&annotation.scatter_chart());
      }
    }
    require(scatters.size() == 2 && scatters[0]->points_size() == 2 &&
                scatters[1]->points_size() == 2 &&
                scatters[1]->points(0).value().first() == 30.0 &&
                scatters[1]->points(0).value().second() == 7.0 &&
                !scatters[1]->points(0).has_size(),
            "each scatter series keeps its own annotation and points");
  }
  // Bubble: sizes ride ChartPoint.size.
  {
    const docv1::PictureScatterChartData* bubbles = nullptr;
    for (const auto& annotation : annotations_of(3)) {
      if (annotation.has_scatter_chart()) bubbles = &annotation.scatter_chart();
    }
    require(bubbles != nullptr && bubbles->points_size() == 2 &&
                bubbles->points(1).has_size() &&
                bubbles->points(1).size() == 1.5,
            "bubble sizes are kept on the points");
  }
}

// An embedded workbook with several sheets keeps every sheet in the
// Document: one group for the object, then one sheet group per sheet,
// named after it, holding that sheet's table. A single-sheet workbook stays
// one table, as before.
void verify_embedded_workbook_sheets() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::EmbeddedObject* object = event.mutable_embedded_object();
    object->set_kind(officev1::EMBEDDED_OBJECT_KIND_SPREADSHEET);
    object->set_name("Book");
    object->set_page_index(0);
    object->set_width_twips(1000);
    object->set_height_twips(500);
    for (const auto& [name, text] :
         {std::pair<std::string, std::string>{"Summary", "K"},
          std::pair<std::string, std::string>{"Detail", "M"}}) {
      officev1::EmbeddedSheet* sheet = object->add_inner_sheets();
      sheet->set_name(name);
      sheet->mutable_table()->set_rows(1);
      sheet->mutable_table()->set_columns(1);
      officev1::TableCellData* cell = sheet->mutable_table()->add_cells();
      cell->set_text(text);
    }
    *object->mutable_inner_table() = object->inner_sheets(0).table();
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();

  std::string book_ref;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.name() == "Book") book_ref = group.self_ref();
  }
  require(!book_ref.empty(), "the workbook is one group named after it");
  std::string found;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() != docv1::GROUP_LABEL_SHEET) continue;
    require(group.parent().ref() == book_ref,
            "sheet " + group.name() + " sits in the workbook group");
    for (const docv1::TableItem& table : document.tables()) {
      if (table.parent().ref() != group.self_ref()) continue;
      found += group.name() + "="
               + (table.data().table_cells_size() > 0
                      ? table.data().table_cells(0).text()
                      : std::string("?"))
               + ";";
    }
  }
  require(found == "Summary=K;Detail=M;",
          "every sheet keeps its table, got: " + found);
  bool attached = false;
  for (const docv1::SubDocumentRef& attachment : document.attachments()) {
    if (attachment.name() == "Book") attached = attachment.item_ref() == book_ref;
  }
  require(attached, "the workbook's attachment points at its group");
}

// Typed wire values keep their types in the Document. A table cell whose
// name anchors nowhere is an unplaced TableCell under its own name, a
// placed cell keeps its name too, a header paragraph names its page style,
// a slide group carries its layout number and master page, and a form
// field's parameters keep their stored types (a tiny double does not round
// to zero, a list stays one list). Nothing rides custom_fields or the
// text-only parameters map.
void verify_typed_values_have_typed_homes() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::TableData* table = event.mutable_table();
    table->set_rows(1);
    table->set_columns(1);
    table->set_page_index(0);
    officev1::TableCellData* cell = table->add_cells();
    cell->set_row(0);
    cell->set_column(0);
    cell->set_name("A1");
    cell->set_text("placed");
    officev1::TableCellData* stray = table->add_cells();
    stray->set_row(-1);
    stray->set_column(-1);
    stray->set_name("?");
    stray->set_text("stray");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::HeaderFooter* header = event.mutable_header_footer();
    header->set_page_style("Landscape");
    officev1::TextRun* run = header->add_paragraphs()->add_runs();
    run->set_text("Letterhead");
    run->set_char_offset(-1);
    run->set_char_length(10);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::Slide* slide = event.mutable_slide();
    slide->set_index(0);
    slide->set_name("Slide 1");
    slide->set_layout(0);
    slide->set_master_page_name("Master A");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::FormField* field = event.mutable_form_field();
    field->set_index(0);
    field->set_kind(officev1::FORM_FIELD_KIND_TEXT);
    field->set_name("typed");
    field->set_selected_index(-1);
    auto add = [&](const std::string& name) {
      officev1::FormFieldParameter* parameter = field->add_parameters();
      parameter->set_name(name);
      return parameter;
    };
    add("flag")->set_bool_value(true);
    add("count")->set_int_value(-7);
    add("tiny")->set_double_value(1e-7);
    add("huge")->set_double_value(1e21);
    add("label")->set_string_value("text");
    officev1::FormFieldParameter* list = add("entries");
    list->add_string_list("alpha");
    list->add_string_list("beta");
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();

  require(document.tables_size() == 1, "typed: one table");
  const docv1::TableItem& table = document.tables(0);
  require(table.meta().custom_fields().empty(),
          "typed: no table cell rides a value map");
  require(table.data().table_cells_size() == 1
              && table.data().table_cells(0).source_name() == "A1",
          "typed: a placed cell keeps its own name");
  require(table.data().unplaced_cells_size() == 1
              && table.data().unplaced_cells(0).source_name() == "?"
              && table.data().unplaced_cells(0).text() == "stray",
          "typed: a cell anchoring nowhere is an unplaced cell");

  const docv1::TextItemBase* header =
      find_text(document, docv1::DOC_ITEM_LABEL_PAGE_HEADER);
  require(header != nullptr && header->meta().custom_fields().empty()
              && header->has_page_style_name()
              && header->page_style_name() == "Landscape",
          "typed: a header paragraph names its page style");

  const docv1::GroupItem* slide = nullptr;
  for (const docv1::GroupItem& group : document.groups()) {
    if (group.label() == docv1::GROUP_LABEL_SLIDE) slide = &group;
  }
  require(slide != nullptr && slide->meta().custom_fields().empty()
              && slide->has_slide() && slide->slide().has_layout_id()
              && slide->slide().layout_id() == 0
              && slide->slide().master_page_name() == "Master A",
          "typed: a slide carries its layout number and master page");

  require(document.field_items_size() == 1, "typed: one field item");
  const docv1::FieldItem& field = document.field_items(0);
  require(field.parameters().empty(),
          "typed: the text-only parameters map stays empty");
  std::map<std::string, const docv1::FieldParameter*> by_name;
  for (const docv1::FieldParameter& parameter : field.typed_parameters()) {
    by_name[parameter.name()] = &parameter;
  }
  require(by_name.size() == 6, "typed: every parameter is kept, got "
                                   + std::to_string(by_name.size()));
  require(by_name["flag"]->has_bool_value() && by_name["flag"]->bool_value(),
          "typed: a bool stays a bool");
  require(by_name["count"]->has_int_value()
              && by_name["count"]->int_value() == -7,
          "typed: an integer stays an integer");
  require(by_name["tiny"]->has_double_value()
              && by_name["tiny"]->double_value() == 1e-7
              && by_name["huge"]->double_value() == 1e21,
          "typed: a double keeps its exact value");
  require(by_name["label"]->string_value() == "text",
          "typed: a string stays a string");
  require(by_name["entries"]->has_string_list()
              && by_name["entries"]->string_list().values_size() == 2
              && by_name["entries"]->string_list().values(1) == "beta",
          "typed: a list stays one list");
}

// Wire fields the worker extracts reach the Document in typed fields: a
// tracked change's comment and the change it superseded, a defined name's
// NamedRangeFlag bits, a database range's auto filter, and a hyperlink's
// target frame and name.
void verify_wire_fields_reach_the_document() {
  grlibre::DoclingMapper mapper;
  mapper.consume(info_event("text", 1, 15840));
  {
    officev1::StreamPagesResponse event;
    officev1::Paragraph* paragraph = event.mutable_paragraph();
    paragraph->set_index(0);
    paragraph->set_page_index(0);
    add_run(paragraph, "Go ", 0LL);
    add_run(paragraph, "home", 3LL);
    officev1::TextRun* link = paragraph->mutable_runs(1);
    link->set_hyperlink_url("https://example.com/");
    link->set_hyperlink_target("_blank");
    link->set_hyperlink_name("Home");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::TrackedChange* change = event.mutable_tracked_change();
    change->set_index(0);
    change->set_kind(officev1::TRACKED_CHANGE_KIND_FORMAT);
    change->set_kind_name("Format");
    change->set_author("Bob");
    change->set_comment("bolded it");
    change->set_char_start(3);
    change->set_char_end(7);
    officev1::TrackedChangeSuccessor* successor = change->mutable_successor();
    successor->set_kind(officev1::TRACKED_CHANGE_KIND_INSERT);
    successor->set_kind_name("Insert");
    successor->set_author("Alice");
    successor->set_epoch_ms(-86400000);
    successor->set_comment("added it");
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::TrackedChange* change = event.mutable_tracked_change();
    change->set_index(1);
    change->set_kind(officev1::TRACKED_CHANGE_KIND_STYLE);
    change->set_kind_name("Style");
    change->set_author("Cara");
    change->set_char_start(7);
    change->set_char_end(9);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetNamedRange* range = event.mutable_sheet_named_range();
    range->set_name("Everything");
    range->set_content("$Data.$A$1:$B$3");
    // FILTER_CRITERIA, PRINT_AREA, COLUMN_HEADER, ROW_HEADER, HIDDEN.
    range->set_type_flags(1 | 2 | 4 | 8 | 16);
    range->set_sheet_index(-1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetNamedRange* range = event.mutable_sheet_named_range();
    range->set_name("Plain");
    range->set_content("$Data.$A$1");
    range->set_type_flags(0);
    range->set_sheet_index(-1);
    mapper.consume(event);
  }
  {
    officev1::StreamPagesResponse event;
    officev1::SheetDatabaseRange* range = event.mutable_sheet_database_range();
    range->set_name("Orders");
    range->set_sheet_index(-1);
    range->set_auto_filter(true);
    mapper.consume(event);
  }
  mapper.consume(status_event(""));
  const docv1::Document& document = mapper.document();

  const docv1::InlineSpan* link = nullptr;
  for (const docv1::BaseTextItem& item : document.texts()) {
    for (const docv1::InlineSpan& span : base_of(item).spans()) {
      if (span.has_hyperlink()) link = &span;
    }
  }
  require(link != nullptr && link->hyperlink_target_frame() == "_blank"
              && link->hyperlink_name() == "Home",
          "wire: a hyperlink keeps its target frame and name");

  require(document.changes_size() == 2, "wire: two change records");
  const docv1::ChangeRecord& change = document.changes(0);
  require(change.kind() == "format" && change.has_kind_enum()
              && change.kind_enum() == docv1::CHANGE_KIND_FORMAT,
          "wire: a tracked change types format");
  const docv1::ChangeRecord& custom_change = document.changes(1);
  require(custom_change.kind() == "style" && !custom_change.has_kind_enum(),
          "wire: an unmapped tracked change keeps raw kind and leaves kind_enum unset");
  require(change.has_comment() && change.comment() == "bolded it",
          "wire: a tracked change keeps its comment");
  require(change.has_successor() && change.successor().kind() == "insert"
              && change.successor().has_kind_enum()
              && change.successor().kind_enum() == docv1::CHANGE_KIND_INSERT
              && change.successor().author() == "Alice"
              && change.successor().has_timestamp()
              && change.successor().timestamp().seconds() == -86400
              && change.successor().comment() == "added it",
          "wire: a tracked change keeps the change it superseded");

  std::map<std::string, const docv1::NamedRange*> ranges;
  for (const docv1::NamedRange& range : document.named_ranges()) {
    ranges[range.name()] = &range;
  }
  const docv1::NamedRange* all = ranges["Everything"];
  require(all != nullptr && all->kind_enum() == docv1::NAMED_RANGE_KIND_NAMED
              && all->filter_criteria() && all->print_area()
              && all->repeat_columns() && all->repeat_rows() && all->hidden(),
          "wire: a defined name keeps its flag bits");
  const docv1::NamedRange* plain = ranges["Plain"];
  require(plain != nullptr && plain->kind_enum() == docv1::NAMED_RANGE_KIND_NAMED
              && !plain->filter_criteria() && !plain->print_area()
              && !plain->repeat_columns() && !plain->repeat_rows()
              && !plain->hidden(),
          "wire: a name without flags sets none");
  require(ranges["Orders"] != nullptr
              && ranges["Orders"]->kind_enum() == docv1::NAMED_RANGE_KIND_DATABASE
              && ranges["Orders"]->auto_filter(),
          "wire: a database range keeps its auto filter");
}

int main() {
  verify_writer_stream();
  verify_calc_stream();
  verify_impress_stream();
  verify_draw_stream();
  verify_partial_stream();
  verify_marks_stream();
  verify_out_of_grid_table_cell();
  verify_code_item_integrity();
  verify_field_runs();
  verify_character_spans();
  verify_typed_cells();
  verify_slide_content();
  verify_page_units_and_format();
  verify_page_rects_name_their_page();
  verify_per_page_style();
  verify_document_meta();
  verify_typed_declarations();
  verify_run_styling();
  verify_header_footer_items_and_page_labels();
  verify_chart_series_kept();
  verify_embedded_workbook_sheets();
  verify_typed_values_have_typed_homes();
  verify_wire_fields_reach_the_document();
  verify_sheet_chart_and_object_fold_into_one_picture();
  verify_chart_series_are_named();
  verify_sheet_grid_starts_at_its_origin();
  std::println("docling_map_test passed");
  return 0;
}
