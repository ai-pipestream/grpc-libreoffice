// grlibre-worker: renders exactly one document, then exits. The parent
// server streams the document over stdin and reads framed response events
// off stdout; isolation comes from this process boundary. A crash or hang
// in the office core dies here, not in the server.

#include <fcntl.h>
#include <linux/magic.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <print>
#include <string>

#include "ai/pipestream/office/v1/office_service.pb.h"
#include "document_passwords.h"
#include "lok_engine.h"

namespace {

// Decodes the argv parts token: "all" selects every part, "all-but-pages"
// selects the same wire default minus page images (every part except
// DOCUMENT_PART_PAGES and the explicit-only DOCUMENT_PART_CELL_LINE_RECTS),
// otherwise the token is DocumentPart numeric values joined by commas (for
// example "2,3"). Values outside (0, 32) are ignored, matching the
// UNSPECIFIED rule.
grlibre::PartSelection parse_parts(const std::string& token) {
  grlibre::PartSelection parts;
  if (token == "all") return parts;
  parts.all = false;
  if (token == "all-but-pages") {
    // Mask every representable part so future DocumentPart values stay
    // included, then drop the two exceptions.
    parts.mask = ~0u & ~1u;
    parts.mask &= ~(1u << ai::pipestream::office::v1::DOCUMENT_PART_PAGES);
    parts.mask &=
        ~(1u << ai::pipestream::office::v1::DOCUMENT_PART_CELL_LINE_RECTS);
    return parts;
  }
  size_t pos = 0;
  while (pos <= token.size()) {
    size_t comma = token.find(',', pos);
    if (comma == std::string::npos) comma = token.size();
    int value = std::atoi(token.substr(pos, comma - pos).c_str());
    if (value > 0 && value < 32) parts.mask |= 1u << value;
    pos = comma + 1;
  }
  return parts;
}

// Empty when stdin fails: a read error must not pass a truncated upload off
// as the whole document.
std::optional<std::string> read_all_stdin() {
  std::string bytes;
  char buffer[1 << 16];
  for (;;) {
    ssize_t got = ::read(STDIN_FILENO, buffer, sizeof buffer);
    if (got == 0) return bytes;
    if (got < 0) {
      if (errno == EINTR) continue;
      return std::nullopt;
    }
    bytes.append(buffer, static_cast<size_t>(got));
  }
}

// The uploaded document must never reach disk. Everything the worker or the
// office core writes (the document, the profile, the core's temp spills)
// lands under the work dir, so requiring the work dir to be RAM-backed
// tmpfs is the single enforcement point. There is deliberately no disk
// fallback: a work dir off tmpfs is a deployment error and the worker
// refuses to run.
bool on_tmpfs(const std::string& path) {
  struct statfs fs;
  return ::statfs(path.c_str(), &fs) == 0 && fs.f_type == TMPFS_MAGIC;
}

// Seeded into the fresh profile before the office core initializes. Without
// it the core writes a .~lock.doc.<ext># sibling next to every loaded
// document and a failed lock write aborts a batch-mode load outright. The
// officecfg setting is the only working off switch in this core: the
// SAL_ENABLE_FILE_LOCKING env var ENABLES advisory locking when set to any
// value, "0" included (sal/osl/unx/file.cxx). The scripting settings switch
// document macros off at the profile level too, so they stay off even for
// a load path that does not pass the engine's explicit load options, and
// keep the core from fetching resources an uploaded document links to (a
// document loaded from the work dir is never a trusted referer), so an
// upload cannot make the worker issue requests from inside the network.
// Graphic swapping stays off: once a document's images pass the core's
// graphic memory limit, an idle timer swaps them out, and that timer's
// sweep (vcl::graphic::MemoryManager::loopAndReduceMemory) segfaults
// intermittently on image-heavy decks, killing the worker mid-stream with
// "Unspecified Application Error". The worker is one document and exits
// when it is done, so there is nothing to reclaim by swapping.
// The slide sorter stays hidden. Shown, it gives a presentation view a
// thumbnail queue that the office core's main loop works through on a timer,
// painting slides at thumbnail scale between the worker's own page paints.
// Those paints share the shapes' cached drawing with the page renders, so
// whether a page reuses a thumbnail-scale drawing depends on timing, and the
// same deck renders with sub-pixel differences from run to run. Nothing
// reads the thumbnails.
// The markers of comments ("AL 1" in a box, where a comment is anchored) are
// not painted on slides: they are the editor's, not the slide's, and the
// comments are typed events. This setting is what the core asks before it
// draws one; hiding the marker's shape does not stop it. A drawing's comments
// are no events, so its pages keep their markers.
constexpr char kProfileSeed[] =
    R"(<?xml version="1.0" encoding="UTF-8"?>
<oor:items xmlns:oor="http://openoffice.org/2001/registry" xmlns:xs="http://www.w3.org/2001/XMLSchema" xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance">
<item oor:path="/org.openoffice.Office.Common/Misc"><prop oor:name="UseLocking" oor:op="fuse"><value>false</value></prop></item>
<item oor:path="/org.openoffice.Office.Common/Security/Scripting"><prop oor:name="DisableMacrosExecution" oor:op="fuse"><value>true</value></prop></item>
<item oor:path="/org.openoffice.Office.Common/Security/Scripting"><prop oor:name="MacroSecurityLevel" oor:op="fuse"><value>3</value></prop></item>
<item oor:path="/org.openoffice.Office.Common/Security/Scripting"><prop oor:name="BlockUntrustedRefererLinks" oor:op="fuse"><value>true</value></prop></item>
<item oor:path="/org.openoffice.Office.Common/Cache/GraphicManager"><prop oor:name="GraphicSwappingEnabled" oor:op="fuse"><value>false</value></prop></item>
<item oor:path="/org.openoffice.Office.Impress/Misc"><prop oor:name="ShowComments" oor:op="fuse"><value>false</value></prop></item>
<item oor:path="/org.openoffice.Office.Impress/MultiPaneGUI/SlideSorterBar/Visible"><prop oor:name="ImpressView" oor:op="fuse"><value>false</value></prop></item>
<item oor:path="/org.openoffice.Office.Impress/MultiPaneGUI/SlideSorterBar/Visible"><prop oor:name="NotesView" oor:op="fuse"><value>false</value></prop></item>
</oor:items>
)";

}  // namespace

int main(int argc, char** argv) {
  if (argc < 7 || argc > 11) {
    std::println(stderr,
                 "usage: grlibre-worker <pages|pdf> <extension> <dpi> "
                 "<max_side_px> <work_dir> <install_path> "
                 "[parts [repair|no-repair [first:last [format[:quality]]]]]");
    return grlibre::kExitRenderFailure;
  }
  grlibre::RenderOptions options;
  options.mode = argv[1];
  options.extension = argv[2];
  options.dpi = std::atoi(argv[3]);
  options.max_side_px = std::atoi(argv[4]);
  options.work_dir = argv[5];
  options.install_path = argv[6];
  // Absent token means every part, so older callers keep full output.
  if (argc >= 8) options.parts = parse_parts(argv[7]);
  // The broken-package repair opt-in. Absent means refuse, matching the
  // wire default; an unknown token is a caller bug and fails loudly.
  if (argc >= 9) {
    std::string repair = argv[8];
    if (repair == "repair") {
      options.allow_package_repair = true;
    } else if (repair != "no-repair") {
      std::println(stderr,
                   "grlibre-worker: unknown repair token \"{}\" (expected "
                   "repair or no-repair)",
                   repair);
      return grlibre::kExitRenderFailure;
    }
  }
  // The 1-based inclusive page range as "first:last"; 0 means unbounded on
  // that side. Absent means every page. The server validated ordering; a
  // malformed token here is a caller bug and fails loudly.
  if (argc >= 10) {
    std::string range = argv[9];
    size_t colon = range.find(':');
    char* first_end = nullptr;
    char* last_end = nullptr;
    if (colon != std::string::npos) {
      options.first_page =
          static_cast<int>(std::strtol(range.c_str(), &first_end, 10));
      options.last_page = static_cast<int>(
          std::strtol(range.c_str() + colon + 1, &last_end, 10));
    }
    if (colon == std::string::npos || first_end != range.c_str() + colon
        || *last_end != '\0' || options.first_page < 0
        || options.last_page < 0) {
      std::println(stderr,
                   "grlibre-worker: malformed page range token \"{}\" "
                   "(expected first:last)",
                   range);
      return grlibre::kExitRenderFailure;
    }
  }
  // The page image encoding as "format" or "format:quality" (png, jpeg,
  // webp). Absent means PNG. The server validated the quality bounds; a
  // malformed token here is a caller bug and fails loudly.
  if (argc == 11) {
    std::string token = argv[10];
    std::string format = token;
    size_t colon = token.find(':');
    if (colon != std::string::npos) {
      format = token.substr(0, colon);
      char* end = nullptr;
      options.image_quality = static_cast<int>(
          std::strtol(token.c_str() + colon + 1, &end, 10));
      if (*end != '\0' || options.image_quality < 1
          || options.image_quality > 100) {
        std::println(stderr, "grlibre-worker: malformed image quality in \"{}\"",
                     token);
        return grlibre::kExitRenderFailure;
      }
    }
    if (format == "png") {
      options.image_format = grlibre::ImageFormat::kPng;
    } else if (format == "jpeg") {
      options.image_format = grlibre::ImageFormat::kJpeg;
    } else if (format == "webp") {
      options.image_format = grlibre::ImageFormat::kWebp;
    } else {
      std::println(stderr, "grlibre-worker: unknown image format token \"{}\"",
                   token);
      return grlibre::kExitRenderFailure;
    }
  }

  {
    // Optional: an older service writes no name, and the fields then print
    // the loaded copy's bare name.
    std::ifstream name_in(options.work_dir + "/source.name", std::ios::binary);
    if (name_in) {
      options.source_name.assign(std::istreambuf_iterator<char>(name_in),
                                 std::istreambuf_iterator<char>());
    }
  }
  {
    std::ifstream extras_in(options.work_dir + "/options.pb", std::ios::binary);
    ai::pipestream::office::v1::StreamOptions extras;
    // The service always writes this file, and it can carry redact_spans:
    // rendering without it would emit text the caller asked to remove.
    if (!extras_in || !extras.ParseFromIstream(&extras_in)) {
      std::println(stderr, "grlibre-worker: cannot read {}/options.pb",
                   options.work_dir);
      return grlibre::kExitRenderFailure;
    }
    {
      if (extras.max_width_px() > 0) options.max_width_px = extras.max_width_px();
      options.grayscale = options.grayscale || extras.grayscale();
      if (extras.tracked_changes() != 0) {
        options.tracked_changes = extras.tracked_changes();
      }
      if (extras.vector_format() != 0) {
        options.vector_format = extras.vector_format();
      }
      if (options.vector_format == 0
          && extras.page_format() ==
                 ai::pipestream::office::v1::PAGE_IMAGE_FORMAT_SVG) {
        // page_format=SVG implies vector pages, but never overrides an
        // explicit PAGE_VECTOR_FORMAT_NONE.
        options.vector_format =
            ai::pipestream::office::v1::PAGE_VECTOR_FORMAT_SVG;
      }
      options.skip_hidden = options.skip_hidden || extras.skip_hidden();
      options.paint_used_range =
          options.paint_used_range || extras.paint_used_range();
      options.include_notes_pages =
          options.include_notes_pages || extras.include_notes_pages();
      if (options.form_values.empty()) {
        for (const auto& value : extras.form_values()) {
          options.form_values.emplace_back(value.name(), value.value());
        }
      }
      if (options.redact_spans.empty()) {
        for (const auto& span : extras.redact_spans()) {
          options.redact_spans.emplace_back(span.char_start(), span.char_end());
        }
      }
      if (options.first_page == 0 && extras.first_page() != 0) {
        options.first_page = extras.first_page();
      }
      if (options.last_page == 0 && extras.last_page() != 0) {
        options.last_page = extras.last_page();
      }
    }
  }

  {
    // Optional: present only when the call carried candidate passwords.
    // Unlinked the moment it is read, so the work dir holds them for no
    // longer than the worker's start-up.
    const std::string path = options.work_dir + "/"
        + std::string(grlibre::kPasswordsFileName);
    std::ifstream passwords_in(path, std::ios::binary);
    if (passwords_in) {
      const std::string bytes((std::istreambuf_iterator<char>(passwords_in)),
                              std::istreambuf_iterator<char>());
      passwords_in.close();
      ::unlink(path.c_str());
      auto passwords = grlibre::decode_passwords(bytes);
      if (!passwords.has_value()) {
        std::println(stderr, "grlibre-worker: malformed {}", path);
        return grlibre::kExitRenderFailure;
      }
      options.passwords = std::move(*passwords);
    }
  }

  std::optional<std::string> upload = read_all_stdin();
  if (!upload) {
    std::println(stderr, "grlibre-worker: reading the document from stdin "
                         "failed: {}", std::strerror(errno));
    return grlibre::kExitRenderFailure;
  }
  std::string document = std::move(*upload);
  if (document.empty()) {
    std::println(stderr, "grlibre-worker: no document bytes on stdin");
    return grlibre::kExitLoadFailure;
  }
  options.input_bytes = static_cast<long>(document.size());
  if (!on_tmpfs(options.work_dir)) {
    std::println(stderr,
                 "grlibre-worker: work dir {} is not on tmpfs; refusing to "
                 "write the uploaded document to disk",
                 options.work_dir);
    return grlibre::kExitWorkDirNotTmpfs;
  }
  // The extension in the filename is load-bearing: delimiter formats (csv,
  // tsv, txt) fall back to a plain Writer text import without it, and the
  // csv/tsv filter preset does not rescue them. The file lives only until
  // the load completes; the engine unlinks it the moment the core has
  // opened its own descriptors on it.
  options.doc_path = options.work_dir + "/doc." + options.extension;
  {
    // Raw POSIX writes so a failure reports the errno of the write that
    // actually failed; iostreams do not guarantee errno survives close().
    int fd = ::open(options.doc_path.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (size_t offset = 0; ok && offset < document.size();) {
      ssize_t wrote = ::write(fd, document.data() + offset,
                              document.size() - offset);
      if (wrote < 0) {
        if (errno == EINTR) continue;
        ok = false;
        break;
      }
      offset += static_cast<size_t>(wrote);
    }
    int saved_errno = errno;
    if (fd >= 0 && ::close(fd) != 0 && ok) {
      ok = false;
      saved_errno = errno;
    }
    if (!ok) {
      std::println(stderr,
                   "grlibre-worker: cannot write {}: {} (is the tmpfs sized "
                   "for the document?)",
                   options.doc_path, std::strerror(saved_errno));
      return grlibre::kExitRenderFailure;
    }
  }
  std::error_code fs_error;
  std::filesystem::create_directories(options.work_dir + "/profile/user", fs_error);
  if (fs_error) {
    std::println(stderr, "grlibre-worker: cannot create the profile: {}",
                 fs_error.message());
    return grlibre::kExitRenderFailure;
  }
  {
    std::string seed_path = options.work_dir + "/profile/user/registrymodifications.xcu";
    std::ofstream seed(seed_path, std::ios::binary);
    seed << kProfileSeed;
    seed.close();
    if (!seed) {
      std::println(stderr, "grlibre-worker: cannot write {}", seed_path);
      return grlibre::kExitRenderFailure;
    }
  }
  // The office core spills document content into TMPDIR: an ODF load keeps
  // one full package copy of the input there for the document's lifetime,
  // and embedded media spill their raw bytes plus derived bitmaps. Pinning
  // TMPDIR inside the tmpfs work dir keeps those spills in RAM; the work
  // dir's removal also collects the empty lu*.tmp directories the core
  // leaks on exit.
  std::string core_tmp = options.work_dir + "/tmp";
  std::filesystem::create_directories(core_tmp, fs_error);
  if (fs_error || ::setenv("TMPDIR", core_tmp.c_str(), 1) != 0) {
    std::println(stderr, "grlibre-worker: cannot point TMPDIR at {}", core_tmp);
    return grlibre::kExitRenderFailure;
  }

  // The office core's thread pool computes a sheet's optimal row heights in
  // parallel, and that pass races: the same xlsx loaded three times gave
  // three different heights for rows of wrapped text (one line in one load,
  // two in the next), so the page size, its image and every row position
  // changed from parse to parse. One pool thread makes the heights the same
  // on every load. The worker is one document, and the server runs workers
  // side by side, so the pool's own parallelism buys little here. An
  // operator who sets MAX_CONCURRENCY keeps their value.
  ::setenv("MAX_CONCURRENCY", "1", 0);

  std::string error;
  int code = grlibre::run_render(options, STDOUT_FILENO, &error);
  if (code != grlibre::kExitOk) {
    std::println(stderr, "grlibre-worker: {}", error);
  }
  if (code == grlibre::kExitRedactionRefused ||
      code == grlibre::kExitExtractionFailed ||
      code == grlibre::kExitOptionRefused) {
    // The parent reads the reason back into the call's status. A refusal
    // names regions and offsets, never document text; a failed extraction
    // names the office core's own error, with redacted text masked.
    std::ofstream refusal(options.work_dir + "/" + grlibre::kRefusalFile,
                          std::ios::binary);
    refusal << error;
  }
  // End the process here, skipping exit-time teardown. This worker never
  // runs DeInitVCL, and letting exit() walk LibreOffice's atexit handlers
  // and static destructors after a render both stalls (destroying the
  // BufferedDecompositionFlusher's condition variable while its thread
  // still waits on it, in exact 2 s quanta) and crashes (tcmalloc's
  // exit-time scavenge dies after an HTML load, turning a finished render
  // into exit 1). Nothing is left to deliver: every frame is a raw ::write
  // to fd 1 and std::cerr is unit-buffered, and run_render returns kExitOk
  // only after the terminal status frame was written, so the exit code
  // stays a faithful completion signal for the parent.
  ::_exit(code);
}
