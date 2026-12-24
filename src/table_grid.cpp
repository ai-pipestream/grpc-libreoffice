#include "table_grid.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <set>
#include <vector>

#include <com/sun/star/beans/XPropertySet.hpp>
#include <com/sun/star/container/XIndexAccess.hpp>
#include <com/sun/star/text/TableColumnSeparator.hpp>
#include <com/sun/star/uno/Exception.hpp>
#include <com/sun/star/uno/Sequence.hxx>

namespace grlibre {

namespace officev1 = ai::pipestream::office::v1;
using css::uno::Reference;
using css::uno::UNO_QUERY;

void parse_cell_name(const std::string& name, int32_t* row, int32_t* column) {
  *row = -1;
  *column = -1;
  size_t pos = 0;
  long col = 0;
  while (pos < name.size() && std::isupper(static_cast<unsigned char>(name[pos]))) {
    col = col * 26 + (name[pos] - 'A' + 1);
    pos++;
  }
  if (pos == 0 || pos >= name.size()) return;
  long row_number = 0;
  size_t digit = pos;
  for (; digit < name.size() &&
         std::isdigit(static_cast<unsigned char>(name[digit]));
       digit++) {
    row_number = row_number * 10 + (name[digit] - '0');
  }
  if (digit == pos || row_number <= 0 || digit != name.size()) return;
  *row = static_cast<int32_t>(row_number - 1);
  *column = static_cast<int32_t>(col - 1);
}

void fill_column_spans(officev1::TableData* table) {
  std::map<int32_t, std::vector<officev1::TableCellData*>> rows;
  for (officev1::TableCellData& cell : *table->mutable_cells()) {
    if (cell.row() < 0 || cell.column() < 0) continue;
    rows[cell.row()].push_back(&cell);
  }
  for (auto& [row, cells] : rows) {
    std::ranges::sort(cells, {}, [](const officev1::TableCellData* cell) {
      return cell->column();
    });
    for (size_t i = 0; i < cells.size(); i++) {
      int32_t next = i + 1 < cells.size() ? cells[i + 1]->column()
                                          : table->columns();
      int32_t span = next - cells[i]->column();
      cells[i]->set_column_span(span > 1 ? span : 1);
    }
  }
}

bool fill_grid_from_separators(const Reference<css::text::XTextTable>& table,
                               officev1::TableData* out) {
  Reference<css::container::XIndexAccess> rows(table->getRows(), UNO_QUERY);
  Reference<css::beans::XPropertySet> table_props(table, UNO_QUERY);
  if (!rows.is() || !table_props.is()) return false;
  sal_Int16 relative_sum = 0;
  try {
    table_props->getPropertyValue("TableColumnRelativeSum") >>= relative_sum;
  } catch (const css::uno::Exception&) {
    return false;
  }
  if (relative_sum <= 0) return false;
  std::vector<std::vector<sal_Int32>> row_edges(rows->getCount());
  for (sal_Int32 r = 0; r < rows->getCount(); r++) {
    css::uno::Sequence<css::text::TableColumnSeparator> separators;
    try {
      Reference<css::beans::XPropertySet> row_props(rows->getByIndex(r), UNO_QUERY);
      if (!row_props.is()) return false;
      row_props->getPropertyValue("TableColumnSeparators") >>= separators;
    } catch (const css::uno::Exception&) {
      return false;
    }
    std::vector<sal_Int32>& edges = row_edges[r];
    edges.push_back(0);
    for (const css::text::TableColumnSeparator& separator : separators) {
      edges.push_back(separator.Position);
    }
    edges.push_back(relative_sum);
    std::ranges::sort(edges);
  }
  // Edges of different rows within half a percent of each other are one
  // edge: the importers round separator positions per row. Two edges of the
  // same row are always two edges, however close: a narrow column (a Word
  // gridAfter of a few twips) is still a column its cell occupies.
  struct Edge {
    sal_Int32 position;
    size_t row;
    size_t place;
  };
  std::vector<Edge> all_edges;
  for (size_t r = 0; r < row_edges.size(); r++) {
    for (size_t i = 0; i < row_edges[r].size(); i++) {
      all_edges.push_back({row_edges[r][i], r, i});
    }
  }
  std::ranges::sort(all_edges, {}, &Edge::position);
  const sal_Int32 tolerance = std::max<sal_Int32>(1, relative_sum / 200);
  std::vector<std::vector<int32_t>> edge_column(row_edges.size());
  for (size_t r = 0; r < row_edges.size(); r++) {
    edge_column[r].assign(row_edges[r].size(), 0);
  }
  int32_t grid_lines = 0;
  sal_Int32 cluster_start = 0;
  std::set<size_t> cluster_rows;
  for (const Edge& edge : all_edges) {
    if (grid_lines == 0 || edge.position - cluster_start > tolerance ||
        cluster_rows.contains(edge.row)) {
      grid_lines++;
      cluster_start = edge.position;
      cluster_rows.clear();
    }
    cluster_rows.insert(edge.row);
    edge_column[edge.row][edge.place] = grid_lines - 1;
  }
  if (grid_lines < 2) return false;
  std::map<int32_t, std::vector<officev1::TableCellData*>> by_row;
  for (officev1::TableCellData& cell : *out->mutable_cells()) {
    if (cell.row() < 0 || cell.column() < 0) continue;
    by_row[cell.row()].push_back(&cell);
  }
  for (auto& [row, cells] : by_row) {
    if (row < 0 || static_cast<size_t>(row) >= row_edges.size()) continue;
    const std::vector<sal_Int32>& edges = row_edges[row];
    // A cell's name letter is its box's place in the row, and the row's
    // separators bound those boxes. The boxes a vertical merge covers are
    // not named, so a row under a merged cell names fewer cells than it has
    // boxes ("B2", "C2" beside a covered A2); indexing the edges by the name
    // keeps those cells on their own columns. A row whose boxes and
    // separators disagree (split cells) keeps its name-derived positions.
    int32_t last_box = -1;
    for (const officev1::TableCellData* cell : cells) {
      last_box = std::max(last_box, cell->column());
    }
    if (edges.size() < static_cast<size_t>(last_box) + 2) continue;
    for (officev1::TableCellData* cell : cells) {
      const size_t box = static_cast<size_t>(cell->column());
      const int32_t left = edge_column[row][box];
      const int32_t right = edge_column[row][box + 1];
      cell->set_column(left);
      cell->set_column_span(std::max<int32_t>(1, right - left));
    }
  }
  out->set_columns(grid_lines - 1);
  return true;
}

}  // namespace grlibre
