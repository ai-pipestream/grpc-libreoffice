// A table that stands in a cell of another table: folded into the Document,
// and read by the real grlibre-worker binary.
// The worker checks skip (exit 77) when LibreOffice is not installed.

#include <algorithm>
#include <filesystem>
#include <print>
#include <string>
#include <vector>

#include "ai/pipestream/document/v1/document.pb.h"
#include "ai/pipestream/office/v1/office_service.pb.h"
#include "docling_map.h"
#include "document_fixture.h"
#include "worker_fixture.h"
#include "worker_runner.h"

namespace {

namespace docv1 = ai::pipestream::document::v1;
namespace officev1 = ai::pipestream::office::v1;

officev1::TableCellData* add_cell(officev1::TableData* table, int row, int column, const std::string& text) {
  officev1::TableCellData* cell = table->add_cells();
  cell->set_row(row);
  cell->set_column(column);
  cell->set_name(std::string(1, static_cast<char>('A' + column)) + std::to_string(row + 1));
  cell->set_text(text);
  return cell;
}

officev1::TableData* hold_table(officev1::TableCellData* cell, int rows, int columns) {
  officev1::TableData* held = cell->add_tables()->mutable_table();
  held->set_index(-1);
  held->set_rows(rows);
  held->set_columns(columns);
  return held;
}

const docv1::TableItem& table_at(const docv1::Document& document, const std::string& ref) {
  for (const docv1::TableItem& table : document.tables()) {
    if (table.self_ref() == ref) return table;
  }
  require(false, "no table has the ref " + ref);
  return document.tables(0);
}

// A table in a cell is a table under the outer one, the cell refers to it,
// and so does the cell's copy in the grid.
void verify_held_tables_fold_under_their_table() {
  grlibre::DoclingMapper mapper;
  officev1::StreamPagesResponse info;
  info.mutable_document_info()->set_document_type("text");
  info.mutable_document_info()->set_page_count(1);
  mapper.consume(info);
  officev1::StreamPagesResponse event;
  officev1::TableData* outer = event.mutable_table();
  outer->set_rows(1);
  outer->set_columns(2);
  officev1::TableData* inner = hold_table(add_cell(outer, 0, 0, "Tab1\nA"), 2, 1);
  add_cell(inner, 0, 0, "Tab1");
  hold_table(add_cell(inner, 1, 0, "A"), 1, 1)->add_cells()->set_text("deep");
  officev1::TableCellData* pair = add_cell(outer, 0, 1, "x\ny");
  add_cell(hold_table(pair, 1, 1), 0, 0, "x");
  add_cell(hold_table(pair, 1, 1), 0, 0, "y");
  mapper.consume(event);

  const docv1::Document& document = mapper.document();
  for (const std::string& error : grlibre::docling_integrity_errors(document)) {
    require(false, "the folded document is sound: " + error);
  }
  require(document.tables_size() == 5, "five tables, got " + std::to_string(document.tables_size()));
  const docv1::TableItem& top = document.tables(0);
  require(top.parent().ref() == "#/body" && document.body().children_size() == 1,
          "only the outer table stands in the body");
  const docv1::TableCell& holder = top.data().table_cells(0);
  require(holder.has_ref() && top.children_size() == 2 && top.children(0).ref() == holder.ref().ref(),
          "the first cell refers to its table, a child of the outer one");
  require(top.data().grid(0).cells(0).ref().ref() == holder.ref().ref(), "the grid's copy of the cell refers to it too");
  const docv1::TableItem& middle = table_at(document, holder.ref().ref());
  require(middle.parent().ref() == top.self_ref() && middle.data().num_rows() == 2 &&
              middle.data().table_cells(0).text() == "Tab1",
          "the held table has its cells");
  const docv1::TableCell& lower = middle.data().table_cells(1);
  require(lower.has_ref() && table_at(document, lower.ref().ref()).parent().ref() == middle.self_ref(),
          "a table held deeper down hangs under the one that holds it");
  const docv1::TableCell& both = top.data().table_cells(1);
  require(both.has_ref() && both.ref().ref().starts_with("#/groups/"), "two tables in one cell stand in a group");
  const docv1::GroupItem& group = document.groups(0);
  require(group.self_ref() == both.ref().ref() && group.parent().ref() == top.self_ref() && group.children_size() == 2,
          "the group hangs under the outer table and holds both");
  require(table_at(document, group.children(0).ref()).data().table_cells(0).text() == "x" &&
              table_at(document, group.children(1).ref()).data().table_cells(0).text() == "y",
          "the two tables keep their order");
}

std::string cell(const std::string& content) {
  return "<table:table-cell>" + content + "</table:table-cell>";
}

std::string row(const std::string& cells) { return "<table:table-row>" + cells + "</table:table-row>"; }

std::string table(const std::string& name, int columns, const std::string& rows) {
  return "<table:table table:name=\"" + name + "\"><table:table-column table:number-columns-repeated=\"" +
         std::to_string(columns) + "\"/>" + rows + "</table:table>";
}

std::string p(const std::string& text) { return "<text:p>" + text + "</text:p>"; }

std::string fodt(const std::string& body) {
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0"
 xmlns:text="urn:oasis:names:tc:opendocument:xmlns:text:1.0"
 xmlns:table="urn:oasis:names:tc:opendocument:xmlns:table:1.0"
 office:version="1.2" office:mimetype="application/vnd.oasis.opendocument.text">
 <office:body><office:text>)" +
         body + "</office:text></office:body></office:document>";
}

std::vector<officev1::TableData> tables_of(const std::string& document) {
  std::vector<std::string> payloads;
  const auto outcome = run("pages", "fodt", document, &payloads);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk, "the document renders: " + outcome.detail);
  std::vector<officev1::TableData> tables;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "an event parses");
    if (event.has_table()) tables.push_back(event.table());
  }
  return tables;
}

std::string grid_text(const officev1::TableData& table) {
  std::string text = std::to_string(table.rows()) + "x" + std::to_string(table.columns()) + ":";
  for (const officev1::TableCellData& cell : table.cells()) text += " " + cell.name() + "=" + cell.text();
  return text;
}

const std::string kInner = table("Inner", 3,
                                 row(cell(p("Tab1")) + cell(p("Tab2")) + cell(p("Tab3"))) +
                                     row(cell(p("A")) + cell(p("B")) + cell(p("C"))));

// The cells of a table in a cell reach the client, and the outer table is
// counted once.
void verify_a_table_in_a_cell_is_read() {
  const auto tables = tables_of(fodt(p("Before") + table("Outer", 1, row(cell(kInner + p("")))) + p("After")));
  require(tables.size() == 1, "one table of the body, got " + std::to_string(tables.size()));
  const officev1::TableData& outer = tables[0];
  require(outer.index() == 0 && outer.cells_size() == 1, "the outer table has its one cell: " + grid_text(outer));
  const officev1::TableCellData& holder = outer.cells(0);
  require(holder.tables_size() == 1, "the cell holds one table, got " + std::to_string(holder.tables_size()));
  const officev1::CellTable& held = holder.tables(0);
  require(held.paragraphs_before() == 0, "no paragraph stands before the table");
  require(held.table().index() == -1, "a table in a cell is not counted");
  require(grid_text(held.table()) == "2x3: A1=Tab1 B1=Tab2 C1=Tab3 A2=A B2=B C2=C",
          "the inner cells are read, got " + grid_text(held.table()));
  require(holder.paragraphs_size() == 1, "the paragraph after the table is the cell's only one");
  for (const officev1::TableCellData& inner : held.table().cells()) {
    require(inner.paragraphs_size() == 1 && inner.column_span() == 1 && inner.row_span() == 1,
            "an inner cell has its paragraph and its spans: " + inner.name());
  }
}

// Paragraphs and tables of one cell keep their order, and so do two tables.
void verify_the_order_in_the_cell_is_kept() {
  const std::string second = table("Second", 1, row(cell(p("only"))));
  const auto tables = tables_of(
      fodt(table("Outer", 2, row(cell(p("lead") + kInner + p("middle") + second + p("tail")) + cell(p("beside"))))));
  require(tables.size() == 1, "one table of the body");
  const officev1::TableCellData& holder = tables[0].cells(0);
  require(holder.text() == "lead\nTab1\nTab2\nTab3\nA\nB\nC\nmiddle\nonly\ntail",
          "the cell's text still runs through its tables, got '" + holder.text() + "'");
  require(holder.paragraphs(0).runs_size() == 1 && holder.paragraphs(0).runs(0).text() == "lead" &&
              holder.paragraphs(1).runs(0).text() == "middle" && holder.paragraphs(2).runs(0).text() == "tail",
          "the cell's paragraphs are its own alone");
  require(holder.paragraphs_size() == 3, "three paragraphs, got " + std::to_string(holder.paragraphs_size()));
  require(holder.tables_size() == 2, "two tables, got " + std::to_string(holder.tables_size()));
  require(holder.tables(0).paragraphs_before() == 1 && holder.tables(1).paragraphs_before() == 2,
          "each table says how many paragraphs stand before it");
  require(grid_text(holder.tables(1).table()) == "1x1: A1=only", "the second table is read");
  require(tables[0].cells(1).tables_size() == 0 && tables[0].cells(1).text() == "beside",
          "the cell beside holds no table");
}

// A table in a table in a table is read to its last cell.
void verify_tables_nest_more_than_once() {
  const std::string deepest = table("Deepest", 1, row(cell(p("bottom"))));
  const std::string middle = table("Middle", 1, row(cell(p("mid") + deepest)));
  const auto tables = tables_of(fodt(table("Outer", 1, row(cell(middle + p(""))))));
  require(tables.size() == 1, "one table of the body");
  const officev1::TableCellData& first = tables[0].cells(0);
  require(first.tables_size() == 1, "the middle table is held");
  const officev1::TableCellData& mid = first.tables(0).table().cells(0);
  require(mid.paragraphs_size() == 1 && mid.paragraphs(0).runs_size() == 1 && mid.paragraphs(0).runs(0).text() == "mid",
          "the middle cell has its own paragraph");
  require(mid.tables_size() == 1, "the middle cell holds one table, got " + std::to_string(mid.tables_size()));
  require(mid.tables(0).paragraphs_before() == 1,
          "one paragraph stands before the deepest table, got " + std::to_string(mid.tables(0).paragraphs_before()));
  require(grid_text(mid.tables(0).table()) == "1x1: A1=bottom", "the deepest cell is read");
}

// A Word file whose one-cell table holds a table of three rows: no cell of
// the inner table is lost.
void verify_a_word_table_in_a_cell_is_read() {
  const auto word_cell = [](const std::string& content) { return "<w:tc>" + content + "</w:tc>"; };
  const auto word_p = [](const std::string& text) { return "<w:p><w:r><w:t>" + text + "</w:t></w:r></w:p>"; };
  std::string inner = "<w:tbl>";
  for (const char* line : {"Tab1 Tab2 Tab3", "A B C", "D E F"}) {
    inner += "<w:tr>";
    const std::string names(line);
    for (size_t at = 0; at < names.size();) {
      const size_t end = std::min(names.find(" ", at), names.size());
      inner += word_cell(word_p(names.substr(at, end - at)));
      at = end + 1;
    }
    inner += "</w:tr>";
  }
  inner += "</w:tbl>";
  const auto events = events_of(
      "docx",
      word_document(word_p("Some text before") + "<w:tbl><w:tr>" + word_cell(inner + "<w:p/>") + "</w:tr></w:tbl>" +
                    word_p("Some text after")),
      "all-but-pages");
  std::vector<officev1::TableData> tables;
  for (const auto& event : events) {
    if (event.has_table()) tables.push_back(event.table());
  }
  require(tables.size() == 1, "one table of the body, got " + std::to_string(tables.size()));
  require(tables[0].cells_size() == 1 && tables[0].cells(0).tables_size() == 1,
          "the one cell holds the table: " + grid_text(tables[0]));
  const std::string inner_text = grid_text(tables[0].cells(0).tables(0).table());
  require(inner_text == "3x3: A1=Tab1 B1=Tab2 C1=Tab3 A2=A B2=B C2=C A3=D B3=E C3=F",
          "every cell of the inner table is read, got " + inner_text);
}

}  // namespace

int main() {
  verify_held_tables_fold_under_their_table();
  if (!std::filesystem::exists(lo_install_path())) {
    std::println("SKIP: LibreOffice not found at {}", lo_install_path());
    return 77;
  }
  verify_a_table_in_a_cell_is_read();
  verify_the_order_in_the_cell_is_kept();
  verify_tables_nest_more_than_once();
  verify_a_word_table_in_a_cell_is_read();
  std::println("nested_table_test OK");
  return 0;
}
