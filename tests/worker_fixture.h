// What the tests that run the real grlibre-worker binary share.
#pragma once

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "worker_runner.h"

inline void require(bool condition, const std::string& what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    std::exit(1);
  }
}

inline std::string worker_path() {
  const char* path = std::getenv("GRLIBRE_WORKER");
  require(path != nullptr, "GRLIBRE_WORKER must point at the worker binary");
  return path;
}

inline std::string lo_install_path() {
  const char* configured = std::getenv("GRLIBRE_LO_PATH");
  return configured != nullptr ? configured : "/usr/lib/libreoffice/program";
}

// The service always stages options.pb, and the worker refuses to run
// without it; an empty file is the all-defaults StreamOptions.
inline void stage_default_options(const std::string& work_dir) {
  std::ofstream out(work_dir + "/options.pb", std::ios::binary);
  out.close();
  require(!out.fail(), "stage options.pb");
}

// Work dirs live on tmpfs, mirroring the service: the worker refuses a
// disk-backed work dir outright.
inline std::string make_work_dir() {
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
inline grlibre::WorkerOutcome run_with_parts(const std::string& mode,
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

inline grlibre::WorkerOutcome run(const std::string& mode, const std::string& extension,
                           const std::string& document,
                           std::vector<std::string>* payloads) {
  return run_with_parts(mode, extension, document, "all", payloads);
}

// Runs the worker with per-request StreamOptions staged as options.pb in
// the work dir, the way the service hands extras to the worker.
inline grlibre::WorkerOutcome run_with_extras(const std::string& mode,
                                       const std::string& extension,
                                       const std::string& document,
                                       const ai::pipestream::office::v1::StreamOptions& extras,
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

// A stored (uncompressed) zip of the given entries: enough of the format
// for the office core to open an OOXML package built in the test.
inline std::string stored_zip(const std::vector<std::pair<std::string, std::string>>& entries) {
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

// Concatenates a pdf-mode payload list into the PDF bytes.
inline std::string fold_pdf(const std::vector<std::string>& payloads) {
  std::string pdf;
  for (const std::string& payload : payloads) {
    ai::pipestream::office::v1::ConvertToPdfResponse event;
    require(event.ParseFromString(payload), "pdf event parses");
    if (event.has_pdf_chunk()) pdf += event.pdf_chunk().data();
  }
  return pdf;
}

// The PDF's text layer, as pdftotext extracts it: what selecting the text,
// copy and paste, or any text extraction recovers from the file.
// Requires poppler-utils.
inline std::string pdf_text(const std::string& pdf) {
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
