# grpc-libreoffice

A C++ gRPC server that renders office documents through LibreOfficeKit.
Clients stream document bytes in and receive either every page as a PNG
image or the document as a PDF, streamed back. Pages render directly from
the office core's tile painter; no intermediate PDF exists on the page path.

The server exists for three reasons:

1. LibreOffice is a desktop process, not a service. LibreOfficeKit embeds the
   office core, and this server puts that behind gRPC with a stable wire
   contract.
2. Crash isolation. Every document is rendered by its own short-lived worker
   process that loads the core, renders, and exits. A crash or hang in the
   core kills one worker; the server maps it to a gRPC status and moves on.
3. Document bytes never touch persistent disk. All per-document writable
   paths (the uploaded document, the office user profile, the office core's
   temp spills) live under a memory-backed tmpfs, verified at startup and
   again by every worker; the uploaded document is deleted the moment the
   office core has loaded it, and a produced PDF streams from the export
   filter without ever being staged as a file. The container runs with a
   read-only root filesystem. One honest limit: tmpfs pages are swappable,
   so on a host with swap enabled the kernel may page document bytes to the
   swap device; run swapless or with encrypted swap where that matters.
   LibreOffice's broken-package repair, which rewrites the upload through
   the core's own staging, is an explicit per-request opt-in
   (`allow_package_repair`) and off by default.

## Request flow

```mermaid
sequenceDiagram
    participant C as Client
    participant S as grlibre-server
    participant W as grlibre-worker
    participant L as LibreOffice core
    C->>S: stream upload chunks + options (StreamPages / ConvertToPdf / ToDocument)
    S->>W: spawn worker, document bytes on stdin
    W->>L: load document (staged on tmpfs, unlinked after load)
    L-->>W: painted pages, typed content, or PDF export stream
    W-->>S: length-prefixed response events on stdout
    S-->>C: DocumentInfo, PageImage / PdfChunk / typed events, RenderStatus
```

## API

`ai.pipestream.office.v1.OfficeRenderService` (see `proto/`, linted with buf
at STANDARD plus COMMENTS):

- `StreamPages(stream StreamPagesRequest) returns (stream StreamPagesResponse)`.
  The client streams the document as chunks, marking the last one `complete`.
  The server responds with `DocumentInfo` (resolved format, page count,
  document class), then one `PageImage` per page in page order (PNG, with
  pixel dimensions, effective DPI, and the name of the page style in force
  on that page), then typed content events, then one final `RenderStatus`.
  Spreadsheets emit one image per sheet, presentations one per slide.

  Typed content comes from the same loaded document the pages were painted
  from, in one pass with no second conversion: `DocumentMetadata` (title,
  author, subject, description, category, keywords, numeric timestamps)
  for every document type,
  and for text documents `Paragraph` events (style, outline level, list
  level, exact caret positions in twips from the live layout, runs with
  font, size, weight, slant, underline, strikethrough, color), `TableData`
  events (grid dimensions and named, addressed cells), and `EmbeddedImage`
  events (original or re-encoded bytes, anchor position, laid-out size),
  `Footnote` events (label, anchor, content runs), `HeaderFooter` content
  per page style, `PageStyleInfo` (page size, margins, columns, in twips),
  `DocumentIndex` events (tables of contents and other generated
  indexes), `TextFrame` events (styled runs, layout anchor, laid-out size,
  and text-chain names), and `Shape` events for text-bearing draw-page
  shapes, imported textboxes included; draw-page groups are recursed, each
  group emitted as its own `Shape` event with `is_group` and its children
  naming their ancestors through `group_path`. Text documents also emit
  `Comment` events (author, initials, date, content, resolved state, reply
  threading, and the anchored range's span and covered text), `TrackedChange`
  events (kind, author, date, span, changed text, and nesting data),
  `Bookmark` events (name, span, covered text), and `FormField` events for
  in-text fieldmarks (checkbox state, dropdown entries and selection, text
  content, every stored parameter) and draw-page form controls (label,
  state, geometry); runs everywhere carry their hyperlink URL, target, and
  name, so link spans fall out of the run offsets. Text in a content control
  is text of its paragraph, and text in the Symbol font arrives as the
  characters the font shows; in a spreadsheet cell the font of the whole cell
  decides, not that of a part of its text. Presentations emit
  slide annotations as `Comment` events with slide-local positions; the
  marker of a comment is no shape and is not painted on the slide's image.
  Drawing documents emit `DrawingShape` events (shape type, name,
  position and size in twips, rotation, group nesting, text runs) in
  page-then-paint order, plus `EmbeddedImage` events for image shapes.
  Embedded objects emit `EmbeddedObject` events for every document class:
  charts with typed numeric series, categories, titles, and a tabular
  projection walked from the live chart model; embedded spreadsheets as a
  used-range cell grid; Math formulas as their StarMath command; and other
  OLE payloads with their replacement graphic, geometry, and class id.
  Spreadsheets emit one `Sheet` header per sheet (name, visibility, tab
  color, used bounds, print areas) followed by `SheetRow` events carrying
  only the used range's non-empty typed cells (cell type, formula, numeric
  value, display string, number-format key and code, merge span), plus
  `SheetCellComment`, `SheetChart`, and `SheetPivotTable` events per sheet
  and `SheetNamedRange` and `SheetDatabaseRange` events per workbook.
  Presentations emit one `Slide` header per slide (name, autolayout,
  master page) followed by `SlideShape` events in paint order, each with
  its placeholder role, geometry in twips, and text paragraphs carrying
  outline depth, plus the speaker-notes shape of each notes page. Body
  runs carry character offsets in a documented annotation text space, so
  standoff annotations (NLP spans) anchor to the stream directly.
  For text documents, `Paragraph`, `TableData`, and `EmbeddedImage` events
  additionally carry true per-line bounding rectangles (`LineBox`, in
  document-absolute twips) measured from the same layout the pages were
  painted from: a wrapping or page-straddling paragraph yields one box per
  laid-out line in reading order, and body paragraph lines also carry the
  item-local code-point boundaries of each line's characters.
  Every event is emitted the moment it exists, so a caller can process page
  images while typed content is still streaming. A problem with one item
  (a property that will not read, an image that will not encode) lands in
  `RenderStatus.warnings` and the walk goes on. An item the office core
  fails part way through reading (a table whose cell walk throws, a cell,
  frame, note, index or object that stops answering, a paragraph that
  loses a text portion, an image that cannot be encoded) is still sent
  with what was read, carrying an `ExtractionGap` that names the failure,
  and `RenderStatus.incomplete_items` counts those items. Typed content that cannot be
  extracted at all, because the office core's UNO context or the loaded
  document cannot be reached or because the walk aborts part way, fails the
  call with `INTERNAL` and the reason: the events already sent are then
  incomplete, and no `RenderStatus` follows them.

  A request can select which parts are emitted through `StreamOptions`
  (`DocumentPart` values, page images included). An empty selection means
  every part except `DOCUMENT_PART_CELL_LINE_RECTS`, which attributes line
  rectangles to individual table cells (`TableCellData.line_rects`) at one
  selection round-trip per cell and therefore must be listed explicitly.
  The work behind an unselected part is skipped, not just its emission.
  `StreamOptions` also carries an optional per-request `render_dpi`
  (clamped to 24-600, zero means the server default); every page reports
  the DPI it actually rendered at in `PageImage.dpi`. A 1-based inclusive
  `first_page`/`last_page` range restricts which pages are painted at all
  (zero means unbounded on that side): pages outside it are never rendered,
  while `DocumentInfo` keeps the full page count and typed content is
  unaffected: page 50 of a 224-page document costs one page's paint, not
  224. Page images encode as lossless PNG by default; a request can select
  lossy JPEG or WebP with a quality knob (`page_format`, `page_quality`,
  default 85), or SVG vector pages (`vector_format` / `page_format=SVG`).
  Every `PageImage` names the encoding it carries in its `format` field.
  Measured on document pages, WebP at the default quality cuts payloads
  2-4x against PNG; JPEG only pays off on photographic pages and can
  exceed PNG on text. `max_width_px` fits each page to a pixel width
  (still clamped by the per-side bound); `grayscale` converts rasters
  before encoding; `timeout_seconds` overrides the per-document deadline.
  `tracked_changes` selects Writer redline display (as-is / final /
  original / show markup). `skip_hidden` omits hidden sheets and slides
  from page images; `paint_used_range` crops spreadsheet pages to the
  used cell range; `include_notes_pages` appends each slide's notes page.
  `form_values` writes named form fields before paint or export, and
  reads each one back; `tracked_changes` and `form_values` are applied or
  the call is refused, never quietly dropped;
  `redact_spans` removes text from the document before anything is
  painted, exported, or extracted (see Redaction below).
  `DocumentInfo` and `RenderStatus` are always sent.
  `DocumentInfo` also carries the layout rectangle of every page in the
  same twips space the typed positions use, so a consumer can map any
  document-absolute position to page-local coordinates.
- `ConvertToPdf`: same upload contract; the response streams the PDF as
  ordered chunks instead of page images. The PDF flows straight from the
  export filter's output stream into the chunk events, so it never exists
  as a service file or as one whole buffer in the worker. The request
  carries the same timeout, tracked-change, form-fill, redact, skip-hidden,
  and page-range knobs as `StreamOptions`.
- `ToDocument`: same upload and `StreamOptions` as `StreamPages`; the
  server folds the event stream into one `ai.pipestream.document.v1.Document`
  and returns it with `DocumentInfo` and `RenderStatus`.
- `GetServiceInfo`: versions, limits, and accepted source formats, for
  orchestrators and tool facades. It also advertises the diskless posture
  (`diskless_documents`), whether `ToDocument` is implemented
  (`document_mapping`), whether `allow_package_repair` actually repairs
  (`package_repair`), and names the LibreOffice-internal temp artifacts
  (`internal_temp_artifacts`) so callers can reason about their own threat
  model. The `ui` field carries the shared demo-shell tab advertisement
  (title, mount path, tooltip).

The source format resolves from the filename extension first and the content
type second; unresolvable documents are rejected with `INVALID_ARGUMENT`.
Accepted formats cover the Word, Excel, and PowerPoint families (modern and
legacy), the OpenDocument families, RTF, CSV, HTML, and plain text.

Errors are gRPC status codes: `INVALID_ARGUMENT` (no bytes, missing complete
flag, unresolvable format, out-of-range options, or the core cannot load
the document), `RESOURCE_EXHAUSTED` (over the byte cap, or the server-wide
upload buffer is full), `UNIMPLEMENTED` (PDF input, see below),
`FAILED_PRECONDITION` (broken package needing repair without the
`allow_package_repair` opt-in, a redaction that cannot be applied to the
whole document, `skip_hidden` / `paint_used_range` on a document whose
sheet or slide visibility or used range cannot be read, a form value
naming no field or one its field cannot take, or a `tracked_changes`
mode that could not be applied), `DEADLINE_EXCEEDED` (per-document timeout or the caller's
deadline, worker killed), `CANCELLED` (the caller cancelled; a running
worker is killed), `INTERNAL` (worker crash, or requested typed content
that could not be extracted). Health checking and
reflection are registered.

The health service answers `SERVING` only for a server that has proven it
can render. Before it listens, the server renders one built-in line of
text through the worker binary and the LibreOffice install it was
configured with and checks that a page image, the typed paragraph, and the
terminal status all come back. If the worker cannot be executed, the
install is missing or will not initialize, or its version cannot be read,
the server prints `Startup failed:` with the reason and exits 1.

A document whose zip package is broken but repairable is a special case:
LibreOffice can only open it through its repair path, which rebuilds the
package from what it can salvage and stages that copy through the core's
own temp machinery. Accepting a rewritten document is gated behind the
explicit `allow_package_repair` request field (default false). By default
such a document fails with `FAILED_PRECONDITION` naming the field; with
the opt-in the worker retries the load with `RepairPackage=true`. A
package that still will not open fails as `INVALID_ARGUMENT`. A broken
package is never repaired silently.

A password-protected document opens when the caller sends its password
with the call, in the initial metadata and never in a request message:
one candidate per `document-password` entry (printable ASCII) or
`document-password-bin` entry (any bytes), at most 16 candidates of at
most 1024 bytes each. gRParse forwards its own callers' candidates this
way. The worker first loads the document as it always does; only when
that fails and candidates were sent does it reload with the core's
password request answered from them, in order. The service passes them to
the worker through an owner-only file in the tmpfs work dir, which the
worker unlinks as soon as it has read it. Nothing is stored or
configured on the server. A protected document that none of the
candidates opens fails as `INVALID_ARGUMENT` with a message naming
`password-protected` and how many candidates were tried, never which;
over-bound metadata is refused with `INVALID_ARGUMENT` before any upload
is buffered.

Redaction (`redact_spans`, on `StreamOptions` and on `ConvertToPdfRequest`)
removes text, not pixels. Before anything is laid out, painted, exported,
or extracted, each span resolves to the text it covers in the annotation
text space, and that text leaves the document model wherever it occurs:
body, tables, headers and footers, footnotes and endnotes, text frames,
drawing shapes and their alt text, comments, fields, content controls,
hyperlink targets (on text, images, shapes, and frames, image maps
included), form controls and their forms, index entries, user-defined
style names, and the document properties. Each character becomes one U+2588 FULL BLOCK drawn
black on black, so the page shows a solid bar. Page images, SVG pages, the
PDF (its text layer and document information included), and every typed
event of the response come from that rewritten model. A span's text splits
per paragraph and is trimmed of surrounding whitespace; matching is exact
and case-sensitive.
Redaction fails closed with `FAILED_PRECONDITION`, and nothing streams,
when a span ends past the annotation text space (spreadsheets,
presentations, and drawings have none, so any span on them is refused),
when the document embeds an object the service cannot inspect (a foreign
OLE object) or one whose content carries the text (every sheet of an
embedded spreadsheet, every title, label, and category of an embedded
chart, and objects nested inside them are inspected), when the text
survives the rewrite anywhere the service can see, such as a tracked
change's author (accept or reject the changes through `tracked_changes` to
redact such a document), or when any of these checks fails to read part
of the document. The reason names the region and the check, never
document text. The pixels of embedded images are not inspected. Every
typed event is checked again on its way out; in pages mode, should that
last guard ever find the text the checks above missed, page images may
already have streamed before the call ends `FAILED_PRECONDITION`.

PDF input is refused with `UNIMPLEMENTED`, before any worker spawns:
LibreOffice reads PDFs through its PDF import (`xpdfimport`), which runs
GPL Poppler, and PDFs belong to the dedicated PDF backends. A PDF is
recognized by a `.pdf` filename extension, by an `application/pdf`
content type when the filename has no known extension, and by a `%PDF-`
signature on the first bytes whatever the filename says. The service
image ships without the PDF import component and without Poppler, which
`scripts/smoke-test.sh` checks on every published image; `pdf` is not in
`GetServiceInfo.supported_formats`.

The repo also carries `ai.pipestream.document.v1`, the pipestream document
structure schema, and a consumer-side mapper (built into the server
library) that folds a `StreamPages` event stream into one such `Document`:
items in typed arenas linked by JSON Pointer refs, groups per sheet, slide,
frame, and drawing group, headers and footers as furniture, speaker notes
on the notes layer, and per-line page-local bounding boxes with exact
per-line charspans as provenance. Character formatting arrives as per-run
inline spans, spreadsheet cells as typed values, and comments, tracked
changes and bookmarks as references into the items they anchor in. The
mapper never touches LibreOffice and builds a valid document from any part
selection. `docs/document-mapping.md` is the ledger of what the fold
captures, what still rides untyped, and what is not captured yet.

## Process model

The server buffers each upload under a hard byte cap, and every buffered
byte also counts against a server-wide upload buffer cap until its request
ends, so concurrent uploads cannot pile up in memory without bound before
they are admitted. It then spawns `grlibre-worker` with the document on
stdin. The worker initializes LibreOfficeKit with its own user profile,
loads the document, and writes length-prefixed response events to stdout,
which the server relays to the gRPC stream as they arrive. A concurrency
gate bounds simultaneous workers; a deadline kills workers that hang, and
it covers the whole worker run, the upload copy into the worker included.
The caller's own deadline caps that deadline, and a caller that cancels or
runs out of time while queued for the gate stops waiting (`CANCELLED` or
`DEADLINE_EXCEEDED`); once its worker runs, cancellation kills it, for
`ToDocument` too. Worker exit codes distinguish "could not load the
document" (client error) from crashes (server error).

Uploaded document bytes never touch disk. Each worker gets a private 0700
work dir on a RAM-backed tmpfs (`GRLIBRE_TMPFS_DIR`, default `/dev/shm`);
the server refuses to start when that directory is not tmpfs, and the
worker refuses a work dir that is not tmpfs, with no disk fallback either
way. The document is staged there just long enough for the office core to
open it and is unlinked the moment the load returns (the core keeps its own
descriptors, so lazy reads of embedded media keep working). The core's own
temp spills (`TMPDIR`) are pinned inside the same tmpfs: an ODF load keeps
a full package copy there for the document's lifetime, and embedded media
spill their raw bytes plus derived bitmaps, so size the tmpfs for the
document plus those spills, times the number of concurrent workers. In pdf
mode the PDF streams straight from the export filter's output stream into
chunk events; the one remaining materialization is LibreOffice-internal
(the pdf filter renders into a named temp file and copies it out, unlinking
it right after), and it lives in the same tmpfs `TMPDIR`. File locking is
disabled through the worker profile, so no `.~lock` siblings are written
anywhere. Document macros never run: every load passes LibreOfficeKit's
`EnableMacrosExecution=false` and `MacroSecurityLevel=3`, and the worker
profile switches macro execution off as well. The profile also blocks
links from untrusted referers, so the office core does not fetch the
pictures or other resources an uploaded document links to.

## Configuration

| Variable | Default | Meaning |
|---|---|---|
| `GRLIBRE_PORT` | `50053` | Listen port |
| `GRLIBRE_MAX_DOCUMENT_MIB` | `500` | Per-document byte cap |
| `GRLIBRE_MAX_UPLOAD_BUFFER_MIB` | per-document cap × concurrent documents | Upload bytes held in memory across all in-flight requests; a chunk that would exceed it fails the request with `RESOURCE_EXHAUSTED` (never below the per-document cap) |
| `GRLIBRE_MAX_CONCURRENT_DOCUMENTS` | `2` | Worker processes in flight |
| `GRLIBRE_TASK_TIMEOUT_SECONDS` | `120` | Per-document deadline |
| `GRLIBRE_RENDER_DPI` | `144` | Default page render DPI; a request may override it via `StreamOptions.render_dpi` |
| `GRLIBRE_MAX_PAGE_PIXELS` | `4096` | Per-side pixel bound; pages downscale to fit |
| `GRLIBRE_LO_PATH` | `/usr/lib/libreoffice/program` | LibreOffice installation; startup fails if a probe render through it fails |
| `GRLIBRE_WORKER` | `grlibre-worker` beside the server binary | Worker binary; startup fails if it cannot be executed |
| `GRLIBRE_TMPFS_DIR` | `/dev/shm` | tmpfs for per-worker work dirs; startup fails if it is not tmpfs |
| `GRLIBRE_METRICS_INTERVAL_SECONDS` | `60` | Metrics line interval, `0` disables |

## Build and run

Requires cmake, a C++17 toolchain, LibreOfficeKit headers
(`libreofficekit-dev`), the LibreOffice SDK (`libreoffice-dev`, for the
typed content extraction that attaches to the in-process UNO model), and
LibreOffice itself at runtime. gRPC and libwebp are fetched and built by
CMake; UNO type headers are generated by cppumaker during the build.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

docker build -t grlibre .
docker run --rm --read-only --tmpfs /tmp:rw,size=1g -p 50053:50053 grlibre
```

The image build runs the full test suite, including real renders through a
headless LibreOffice, before an image can exist. The image carries the
license texts of everything statically linked into the two binaries in
`/opt/grlibre/licenses/`. Tests author their fixtures in memory; the render
tests skip cleanly on machines without LibreOffice.

## Demo kit

The repo carries a self-contained demo and evaluation kit around the server;
none of it is needed to build or run the service itself.

![The demo frontend rendering a docx: pages stream in as thumbnails while
live stats show time to first page, pages per second, and typed-content
counts.](docs/frontend.png)

`fixtures/fetch.sh` downloads (or locally converts) a sample document set:
docx, doc, xlsx, xls, pptx, odt, rtf, including a 224-page docx for
stress runs.

`frontend/` is a demo web UI: a small Node BFF speaks gRPC to the server
and streams events to the browser, which shows page images popping in as
they arrive, live timing stats, typed-content counts, and one-click PDF
download. Render options (DPI, page range, PNG/JPEG/WebP/SVG page format
with a quality knob, grayscale, fit-to-width, tracked-change display,
skip-hidden / used-range / notes pages, and a per-request timeout) sit
above the results. Run `npm install && npm start` in `frontend/`, then open
`http://localhost:8080`.

`clients/` holds example clients in Python, Node.js, and Java. Each is a
small CLI with `info`, `pages <file> [outdir]`, `pdf <file> [out.pdf]`,
and `todoc <file>`. `pages` exposes the `StreamOptions` knobs (`--dpi`,
`--first-page`/`--last-page`, `--format`/`--quality`, `--parts`,
`--max-width`, `--grayscale`, `--timeout`, `--tracked-changes`,
`--skip-hidden`, `--used-range`, `--notes`, `--form`, `--redact`,
`--repair`). See `clients/README.md`.

`bench/run.sh` is the speed test: per-document latency (time to first
page, total, pages/sec) in pages-only, full-extraction, and PDF modes,
plus a concurrency sweep for throughput. See `bench/README.md` for sample
numbers.

`scripts/e2e-smoke.sh` boots a private server on a free port, streams a
fixture through `StreamPages` and `ConvertToPdf`, and fails loudly on any
regression; it is the quickest "is the tree healthy" check after a build.

`scripts/demo.sh` is the one-command demo: it builds the server if needed,
boots it and the frontend (idempotently), verifies the wiring, and prints
the URL. `scripts/demo.sh --stop` tears both down.
