#include "cell_runs.h"

#include <string>

namespace grlibre {

namespace officev1 = ai::pipestream::office::v1;

google::protobuf::RepeatedPtrField<officev1::TextRun> cell_runs(const officev1::TableCellData& cell) {
  google::protobuf::RepeatedPtrField<officev1::TextRun> runs;
  std::string text;
  for (const officev1::Paragraph& paragraph : cell.paragraphs()) {
    if (&paragraph != &cell.paragraphs(0)) {
      officev1::TextRun* line_break = runs.Add();
      line_break->set_text("\n");
      line_break->set_char_length(1);
      line_break->set_highlight_rgb(-1);
      text += "\n";
    }
    for (const officev1::TextRun& run : paragraph.runs()) {
      *runs.Add() = run;
      text += run.text();
    }
  }
  if (text != cell.text()) runs.Clear();
  return runs;
}

}  // namespace grlibre
