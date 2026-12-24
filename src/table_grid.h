// Where the cells of a text table stand on the grid its rows share.
#pragma once

#include <cstdint>
#include <string>

#include <com/sun/star/text/XTextTable.hpp>
#include <com/sun/star/uno/Reference.hxx>

#include "ai/pipestream/office/v1/office_service.pb.h"

namespace grlibre {

// "B7" -> row 6, column 1. Split-cell names ("B7.1.2") have no base-grid
// position of their own and report -1/-1; the name itself stays on the wire,
// and the anchoring cell it starts from is recoverable from it.
void parse_cell_name(const std::string& name, int32_t* row, int32_t* column);

// Derives each cell's column span from the gaps between the cell names of
// its row: a horizontal merge is the only thing that makes a text table's
// row jump from A1 straight to C1, and the width of the jump is the merged
// cell's span. Cells with no base-grid position of their own keep span 1.
void fill_column_spans(ai::pipestream::office::v1::TableData* table);

// Lays a text table's cells onto the column grid its rows share. A Writer
// table names cells per row (a row of three cells is A, B, C whatever the
// row above holds), so names alone cannot say that a three-cell header sits
// over five columns; the rows' column separators can. Every row's
// separators, in the table's relative width space, merge into one ordered
// edge set; a cell's column and span are its left and right edges' places
// in that set. False when the separators are unavailable, leaving the
// name-derived positions in place.
bool fill_grid_from_separators(const css::uno::Reference<css::text::XTextTable>& table,
                               ai::pipestream::office::v1::TableData* out);

}  // namespace grlibre
