#pragma once

#include "lok_engine.h"

namespace grlibre {

// Runs the typed walk once over the pictures of the loaded document (the
// IMAGES and EMBEDDED_OBJECTS parts the request selected), before its pages
// are painted, rasterizing only the metafile ones, and drops every event
// and warning it makes.
//
// A metafile picture (WMF, EMF, a chart's replacement graphic) is encoded
// as PNG from a raster the office core renders on first use and keeps.
// Painting a page also decomposes those metafiles for the page's view and
// keeps that decomposition for a few seconds; a raster first rendered
// while it is still there takes it over, and its anti-aliased edges come
// out a few levels different from one rendered after it expired. Rendering
// every picture's raster before painting makes the bytes the same however
// fast the pages painted, and the same as a request without pages.
void render_pictures_before_painting(const PartSelection& requested);

}  // namespace grlibre
