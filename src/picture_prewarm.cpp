#include "picture_prewarm.h"

#include <string>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "uno_extract.h"

namespace grlibre {

namespace officev1 = ai::pipestream::office::v1;

void render_pictures_before_painting(const PartSelection& requested) {
  PartSelection pictures;
  pictures.all = false;
  for (const int part : {officev1::DOCUMENT_PART_IMAGES, officev1::DOCUMENT_PART_EMBEDDED_OBJECTS}) {
    if (requested.wants(part)) pictures.mask |= 1u << part;
  }
  if (pictures.mask == 0) return;
  // The real walk after painting reports whatever goes wrong; this one only
  // leaves the rasters behind.
  std::vector<std::string> warnings;
  std::string failure;
  int incomplete = 0;
  struct RenderOnly {
    RenderOnly() { set_metafile_render_only(true); }
    ~RenderOnly() { set_metafile_render_only(false); }
    RenderOnly(const RenderOnly&) = delete;
    RenderOnly& operator=(const RenderOnly&) = delete;
  } render_only;
  emit_typed_content(
      pictures, /*probe=*/nullptr, [](const google::protobuf::MessageLite&) { return true; },
      &warnings, &failure, &incomplete);
}

}  // namespace grlibre
