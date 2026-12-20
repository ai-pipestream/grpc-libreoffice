// Runs the real grlibre-worker against a headless LibreOffice: a metafile
// picture must encode to the same PNG whether or not the slide was painted
// first. Skips (exit 77) when soffice is not installed.
//
// Painting draws the metafile and leaves render state cached on its graphic
// object for a few seconds; encoding from that object while the state was
// still there gave different anti-aliased pixels than encoding after it was
// dropped, so picture bytes changed with how fast the pages painted.

#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "worker_runner.h"

namespace {

namespace officev1 = ai::pipestream::office::v1;

void require(bool condition, const std::string& what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    std::exit(1);
  }
}

std::string lo_install_path() {
  const char* configured = std::getenv("GRLIBRE_LO_PATH");
  return configured != nullptr ? configured : "/usr/lib/libreoffice/program";
}

void put16(std::string* out, int value) {
  out->push_back(static_cast<char>(value & 0xff));
  out->push_back(static_cast<char>((value >> 8) & 0xff));
}

void put32(std::string* out, uint32_t value) {
  put16(out, static_cast<int>(value & 0xffff));
  put16(out, static_cast<int>(value >> 16));
}

void record(std::string* out, int function, const std::vector<int>& params) {
  put32(out, static_cast<uint32_t>(3 + params.size()));
  put16(out, function);
  for (int param : params) put16(out, param);
}

// A plain (not placeable) WMF in the form of 1990s clip art: anisotropic
// map mode, a window whose origin is far from zero, no outline, and one
// winding-filled polygon of 80 thin spikes. The many sliver edges make the
// anti-aliased raster depend on render state left over from painting;
// simpler shapes encode alike either way and hide the bug.
std::string spiked_wmf() {
  constexpr int kLeft = 974;
  constexpr int kTop = -1872;
  constexpr int kCentreX = 1215;
  constexpr int kCentreY = -1580;
  std::vector<int> star = {1, 81};      // one polygon, 80 points and the first again
  for (int i = 0; i <= 80; ++i) {
    const double angle = 2 * std::numbers::pi * (i % 80) / 80;
    const double radius = i % 2 == 0 ? 110 : 210;
    star.push_back(static_cast<int>(std::lround(kCentreX + radius * std::cos(angle))));
    star.push_back(static_cast<int>(std::lround(kCentreY + radius * std::sin(angle))));
  }
  std::string body;
  record(&body, 0x0103, {8});               // SETMAPMODE anisotropic
  record(&body, 0x020B, {kTop, kLeft});     // SETWINDOWORG y, x
  record(&body, 0x020C, {581, 512});        // SETWINDOWEXT y, x
  record(&body, 0x02FA, {5, 0, 0, 0, 0});   // CREATEPENINDIRECT null pen, object 0
  record(&body, 0x012D, {0});
  record(&body, 0x02FC, {0, 0x6F3D, 0x00B1, 0});  // CREATEBRUSHINDIRECT, object 1
  record(&body, 0x012D, {1});
  record(&body, 0x0106, {2});               // SETPOLYFILLMODE winding
  record(&body, 0x0538, star);              // POLYPOLYGON
  record(&body, 0x0000, {});                // EOF

  std::string header;
  put16(&header, 1);                        // memory metafile
  put16(&header, 9);                        // header size in words
  put16(&header, 0x0300);
  put32(&header, static_cast<uint32_t>((18 + body.size()) / 2));
  put16(&header, 2);                        // objects
  put32(&header, static_cast<uint32_t>(3 + star.size()));  // largest record, words
  put16(&header, 0);
  return header + body;
}

std::string base64(const std::string& in) {
  static const char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < in.size(); i += 3) {
    const uint32_t n = (static_cast<unsigned char>(in[i]) << 16)
        | (static_cast<unsigned char>(in[i + 1]) << 8) | static_cast<unsigned char>(in[i + 2]);
    for (int shift : {18, 12, 6, 0}) out.push_back(kTable[(n >> shift) & 63]);
  }
  if (i < in.size()) {
    uint32_t n = static_cast<unsigned char>(in[i]) << 16;
    if (i + 1 < in.size()) n |= static_cast<unsigned char>(in[i + 1]) << 8;
    out.push_back(kTable[(n >> 18) & 63]);
    out.push_back(kTable[(n >> 12) & 63]);
    out.push_back(i + 1 < in.size() ? kTable[(n >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

std::string presentation_with_metafile() {
  return R"(<?xml version="1.0" encoding="UTF-8"?>
<office:document xmlns:office="urn:oasis:names:tc:opendocument:xmlns:office:1.0" xmlns:draw="urn:oasis:names:tc:opendocument:xmlns:drawing:1.0" xmlns:svg="urn:oasis:names:tc:opendocument:xmlns:svg-compatible:1.0" xmlns:style="urn:oasis:names:tc:opendocument:xmlns:style:1.0" xmlns:fo="urn:oasis:names:tc:opendocument:xmlns:xsl-fo-compatible:1.0" xmlns:presentation="urn:oasis:names:tc:opendocument:xmlns:presentation:1.0" office:version="1.3" office:mimetype="application/vnd.oasis.opendocument.presentation">
 <office:automatic-styles><style:page-layout style:name="PM1"><style:page-layout-properties fo:page-width="28cm" fo:page-height="21cm"/></style:page-layout></office:automatic-styles>
 <office:master-styles><style:master-page style:name="Default" style:page-layout-name="PM1"/></office:master-styles>
 <office:body><office:presentation>
  <draw:page draw:name="Slide1" draw:master-page-name="Default">
   <draw:frame draw:name="Clip" svg:x="18cm" svg:y="12cm" svg:width="4.5cm" svg:height="5.1cm">
    <draw:image><office:binary-data>)" + base64(spiked_wmf()) + R"(</office:binary-data></draw:image>
   </draw:frame>
  </draw:page>
 </office:presentation></office:body>
</office:document>
)";
}

// The bytes of each EmbeddedImage the worker emits, in order.
std::vector<std::string> picture_bytes(const std::string& parts_token, std::string* mime) {
  const char* base = std::getenv("GRLIBRE_TMPFS_DIR");
  std::string pattern = std::string(base != nullptr && *base != '\0' ? base : "/dev/shm")
      + "/grlibre-metafile-XXXXXX";
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  require(::mkdtemp(buffer.data()) != nullptr, "mkdtemp");
  const std::string work_dir = buffer.data();
  { std::ofstream options(work_dir + "/options.pb", std::ios::binary); }
  const char* worker = std::getenv("GRLIBRE_WORKER");
  require(worker != nullptr, "GRLIBRE_WORKER must point at the worker binary");
  std::vector<std::string> payloads;
  const grlibre::WorkerOutcome outcome = grlibre::run_worker(
      {worker, "pages", "fodp", "96", "2048", work_dir, lo_install_path(), parts_token},
      presentation_with_metafile(), std::chrono::milliseconds(120000), 256u * 1024 * 1024,
      [&payloads](std::string&& payload) {
        payloads.push_back(std::move(payload));
        return true;
      });
  std::error_code ignored;
  std::filesystem::remove_all(work_dir, ignored);
  require(outcome.kind == grlibre::WorkerOutcome::Kind::kOk,
          "the worker renders (" + parts_token + "): " + outcome.detail);
  std::vector<std::string> pictures;
  officev1::StreamPagesResponse event;
  for (const std::string& payload : payloads) {
    require(event.ParseFromString(payload), "an event parses");
    if (!event.has_embedded_image()) continue;
    pictures.push_back(event.embedded_image().data());
    *mime = event.embedded_image().mime_type();
  }
  return pictures;
}

void verify_painted_and_unpainted_metafile_encode_alike() {
  std::string painted_mime;
  std::string unpainted_mime;
  const std::vector<std::string> painted = picture_bytes("all", &painted_mime);
  const std::vector<std::string> unpainted = picture_bytes("all-but-pages", &unpainted_mime);
  require(painted.size() == 1 && unpainted.size() == 1, "one picture either way");
  require(painted_mime == "image/png" && unpainted_mime == "image/png",
          "a metafile ships as PNG, not " + painted_mime);
  require(painted.front().starts_with("\x89PNG"), "the bytes are a PNG");
  require(painted.front() == unpainted.front(),
          "the PNG is the same whether or not the slide was painted first ("
              + std::to_string(painted.front().size()) + " vs "
              + std::to_string(unpainted.front().size()) + " bytes)");
}

}  // namespace

int main() {
  if (!std::filesystem::exists(lo_install_path() + "/soffice")
      && !std::filesystem::exists(lo_install_path() + "/soffice.bin")) {
    std::println("metafile-picture-test: no LibreOffice at {}, skipped", lo_install_path());
    return 77;
  }
  verify_painted_and_unpainted_metafile_encode_alike();
  std::println("metafile-picture-test: ok");
  return 0;
}
