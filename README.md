# Vireo

A lightweight, fast, hackable web browser, written in C++ with its own engine, **Talon**.
No Chromium, no WebKit, no Gecko.

## Layout

```
src/talon/     the engine (no UI, no platform code)
  dom/         DOM tree: Document, Element, Text, Comment
  html/        HTML tokenizer + tree builder
  net/         URL parser, TCP/TLS connections, HTTP/1.1 client, loader
  text/        character encodings (UTF-8, windows-1252)
  css/         CSS parser, selector matching, cascade, default stylesheet
  layout/      box tree, block & inline layout, line breaking, fonts (FreeType + fontconfig)
  gfx/         software canvas, image decoding (PNG/JPEG/GIF/WebP) and scaling, PNG output,
               vector paths: anti-aliased fill (non-zero/even-odd) and strokes
  svg/         SVG renderer for inline <svg> and SVG image files
  paint/       CSS colors, display list, rasterizer
  Page.*       the pipeline: load → parse → style → layout → display list, hit testing
src/vireo/     the browser window (SDL3): toolbar, address bar, scrolling, links, history
src/vireo/     the browser application
tests/         engine tests and sample pages
```

## Build

Needs a C++23 compiler, CMake, OpenSSL, zlib, FreeType, fontconfig, SDL3, libpng,
libjpeg-turbo, giflib and libwebp
(`pacman -S cmake openssl zlib freetype2 fontconfig sdl3 libpng libjpeg-turbo giflib libwebp`).

```sh
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build                        # run tests
./build/vireo                                 # open the browser
./build/vireo example.com                     # open a page in the browser
./build/vireo --screenshot=out.png example.com  # render to a PNG, no window
./build/vireo --dom example.com               # print the DOM tree
./build/vireo --headers --time https://en.wikipedia.org/wiki/Kestrel
./build/vireo --source example.com            # print the page source
./build/vireo --style example.com             # print the styled tree (computed CSS)
./build/vireo --layout example.com            # print box positions and lines
./build/vireo tests/pages/hello.html          # local files work too
```

## Roadmap

1. **HTML → DOM** ✅ tokenizer, entities, implied tags, raw text, error recovery
2. **Networking** ✅ URL parser, HTTP/1.1 client, HTTPS with certificate checks
   (OpenSSL), redirects, chunked bodies, gzip/deflate, charset detection
3. **CSS** ✅ parser, @media, selectors & combinators, specificity, !important,
   inline styles, inheritance, shorthands, var(), em/rem/% font sizes
4. **Layout** ✅ block boxes (widths, auto margins, padding, borders, box-sizing,
   min/max sizes, sibling margin collapsing), inline layout (line breaking, <br>,
   white-space, text-align, line-height), inline-block shrink-to-fit, replaced elements
5. **Paint + window** ✅ backgrounds, borders, text, underlines, list markers, opacity;
   SDL3 window with address bar (URLs, files or web search), back/forward/reload,
   scrolling, link clicks, #anchors, hover status, keyboard shortcuts
6. **Images** ✅ PNG, JPEG, GIF, WebP and data: URLs; natural sizes and aspect ratios;
   background-image with repeat, position and size (cover/contain); parallel loading
   of images and stylesheets
7. **Non-blocking loading** ✅ pages load on a background thread; the page shows as
   soon as its HTML and CSS are ready and images fill in after; stop button / Esc,
   cancellation within ~100 ms, progress bar
8. **Flexbox & floats** ✅ flex row/column (+reverse), wrap, gap, order, grow/shrink
   with min/max freezing and automatic minimum size, justify-content, align-items/self,
   stretch, auto margins; floats with line wrapping around them, clear, float stacking,
   block formatting contexts (overflow, flow-root); range-syntax media queries
9. **Positioning** ✅ relative, absolute (insets, stretching, auto-margin centering,
   shrink-to-fit, static position), fixed (doesn't scroll, clickable), inset shorthand;
   positioned boxes paint on top by z-index; overflow clipping
10. **CSS Grid** ✅ track lists (px, %, fr, auto, min/max-content, minmax, fit-content,
    repeat, auto-fill/auto-fit), template areas, grid-template shorthand, line-based
    placement with span and negative lines, auto-placement, track sizing, item
    alignment, gaps; also calc()/min()/max()/clamp() and keyframe end states
11. **Tables** ✅ automatic table layout (min/max-content columns, colspan, rowspan,
    border-spacing, border-collapse spacing, captions, row groups, vertical-align),
    HTML presentational attributes (width, bgcolor, cellpadding, cellspacing, align,
    valign, border, font), quirks mode for pages without a doctype, <center>
12. **SVG** ✅ own renderer: paths (all commands incl. arcs), rect/circle/ellipse/line/
    polyline/polygon, g, use/symbol, viewBox + preserveAspectRatio, transforms, fill/
    stroke/opacity, fill-rule, currentColor, CSS styling; inline and as image files,
    re-rendered sharply at their displayed size
13. **Browser UI**: tabs, config file, find in page
14. **Speed & polish**: forms, caching, connection reuse, profiling
15. **JavaScript**: much later

### Known gaps

Networking: no connection reuse (keep-alive), HTTP/2, cookies, caching, proxies,
Brotli, or data: URLs yet. Encodings beyond UTF-8 and windows-1252.

CSS: :nth-child/:is/:where/:has, @import, calc(), units other than for font-size
(resolved at layout), Bloom-filtered descendant matching, parallel stylesheet loading.

SVG: text, real gradients and patterns, clip paths, masks, filters, dashes, miter joins.

Paint: animated GIFs, gradients, partial opacity on images, CSS masks, rounded corners, shadows, z-index.

Layout: sticky positioning (acts as relative), stacking contexts beyond z-index
order, subgrid, grid-auto-flow: column/dense, table-layout: fixed, collapsed table
borders, running CSS animations (only end states), web fonts, parent/child margin
collapsing, text shaping (HarfBuzz), font fallback for missing glyphs.

HTML parser: table/select insertion modes (no implied `<tbody>`), the adoption agency algorithm
for misnested formatting tags, foster parenting, SVG/MathML, `<template>`, and the
full named character reference table.
