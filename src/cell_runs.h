// The runs of a text table's cell as one stretch of text.
#pragma once

#include <google/protobuf/repeated_field.h>

#include "ai/pipestream/office/v1/office_service.pb.h"

namespace grlibre {

// The runs of all paragraphs of the cell, with a line break between two of
// them. Nothing when they are not the cell's text, as with a table in it.
google::protobuf::RepeatedPtrField<ai::pipestream::office::v1::TextRun> cell_runs(
    const ai::pipestream::office::v1::TableCellData& cell);

}  // namespace grlibre
