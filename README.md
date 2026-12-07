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
  css/         CSS parser, selector matching, cascade, lengths & calc(), default stylesheet
  layout/      box tree; block, inline, flex, grid, table and positioned layout; fonts
  gfx/         software canvas, image decoding (PNG/JPEG/GIF/WebP) and scaling, PNG output,
               vector paths: anti-aliased fill (non-zero/even-odd) and strokes
  svg/         SVG renderer for inline <svg> and SVG image files
  paint/       CSS colors, display list, rasterizer
  Page.*       the pipeline: load → parse → style → layout → display list, hit testing
src/vireo/     the browser application (SDL3 window, toolbar, address bar, tabs)
tests/         engine tests and sample pages
```

## Build

Needs a C++23 compiler, CMake, OpenSSL, zlib, FreeType, fontconfig, HarfBuzz, SDL3, libpng,
libjpeg-turbo, giflib, libwebp and QuickJS-ng
(`pacman -S cmake openssl zlib freetype2 fontconfig harfbuzz sdl3 libpng libjpeg-turbo giflib libwebp quickjs-ng`).

```sh
cmake -B build -G Ninja
cmake --build build
./build/vireo                                   # open the browser
./build/vireo example.com                       # open a page in the browser
./build/vireo a.com b.com                       # one tab per URL
./build/vireo --screenshot=out.png example.com  # render to a PNG, no window
./build/vireo --dom example.com                 # print the DOM tree
./build/vireo --headers --time https://en.wikipedia.org/wiki/Kestrel
./build/vireo --source example.com              # print the page source
./build/vireo --no-js example.com               # don't run the page's scripts
./build/vireo --js=script.js                    # run a JavaScript file
./build/vireo --style example.com               # print the styled tree (computed CSS)
./build/vireo --layout example.com              # print box positions and lines
./build/vireo tests/pages/hello.html            # local files work too
```

The build is kept light so it doesn't take over the machine: two compilers at
a time (each needs up to ~450 MB), at low CPU priority, with `-O2`. A clean
build peaks around 0.8 GB of RAM. Options:

```sh
cmake -B build -G Ninja -DVIREO_JOBS=8     # more compilers at once on a big machine
cmake -B build -G Ninja -DVIREO_NICE=OFF   # normal CPU priority
cmake -B build -G Ninja -DVIREO_TESTS=ON   # also build the tests
ctest --test-dir build                     # then run them
```

## Using Vireo

| Keys | |
|---|---|
| `Ctrl+T` / `Ctrl+W` / `Ctrl+Shift+T` | new tab / close tab / reopen closed tab |
| `Ctrl+Tab`, `Ctrl+PgDn`/`PgUp`, `Ctrl+1`…`9` | switch tabs |
| `Ctrl+L` | address bar (URLs, files, or words to search) |
| `Tab` / `Shift+Tab` | next / previous form field; `Enter` submits, `Esc` leaves the field |
| `Ctrl+F`, `F3` / `Shift+F3` | find in page, next / previous match |
| `Alt+Left` / `Alt+Right`, `F5`, `Esc` | back / forward, reload, stop |
| middle-click or `Ctrl`+click a link | open it in a background tab |
| drag, double-click, `Ctrl+A` / `Ctrl+C` | select text, select a word, select all / copy |
| `Space`, arrows, `PgUp`/`PgDn`, `Home`/`End` | scroll |
| `Ctrl+=` / `Ctrl+-` / `Ctrl+0`, `Ctrl`+wheel | zoom in / out / reset (per tab) |
| `Ctrl+D` or the star | bookmark the page (again to remove) |
| `Ctrl+H`, `Ctrl+Shift+O`, `Ctrl+J` | history, bookmarks, downloads |
| typing in the address bar | suggestions from bookmarks and history (arrows + `Enter`) |
| `Ctrl+Q` | quit (open tabs come back next time) |

Settings are in `~/.config/vireo/config`, created with comments on first run:

```ini
homepage = about:home
search = https://html.duckduckgo.com/html/?q=%s
theme = light            # or dark
window_width = 1280
window_height = 860
scroll_step = 60
restore_session = true
cookies = true           # long-lived cookies are kept in ~/.local/share/vireo/cookies
history = true           # remember visited pages (~/.local/share/vireo/history)
javascript = true        # run page scripts (QuickJS-ng)
scale = auto             # high-DPI: auto asks the system, or e.g. 1.5 / 2
download_dir =           # empty: your Downloads folder
cache_size = 100         # MB of HTTP cache in ~/.cache/vireo/http (0 = off)
```

Downloads (attachments and files Vireo can't show, like archives and PDFs)
stream straight to disk while you keep browsing; they show in a bar at the
bottom and on `about:downloads`.

## Roadmap

### Done

1. **HTML → DOM** ✅ tokenizer, entities, implied tags, raw text, error recovery
2. **Networking** ✅ URL parser, HTTP/1.1 client, HTTPS with certificate checks
   (OpenSSL), redirects, chunked bodies, gzip/deflate, charset detection, data: URLs
3. **CSS** ✅ parser, @media (incl. range syntax), selectors & combinators, specificity,
   !important, inline styles, inheritance, shorthands, var(), calc()/min()/max()/clamp()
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
   block formatting contexts (overflow, flow-root)
9. **Positioning** ✅ relative, absolute (insets, stretching, auto-margin centering,
   shrink-to-fit, static position), fixed (doesn't scroll, clickable), inset shorthand;
   positioned boxes paint on top by z-index; overflow clipping
10. **CSS Grid** ✅ track lists (px, %, fr, auto, min/max-content, minmax, fit-content,
    repeat, auto-fill/auto-fit), template areas, grid-template shorthand, line-based
    placement with span and negative lines, auto-placement, track sizing, item
    alignment, gaps; keyframe end states
11. **Tables** ✅ automatic table layout (min/max-content columns, colspan, rowspan,
    border-spacing, border-collapse spacing, captions, row groups, vertical-align),
    HTML presentational attributes (width, bgcolor, cellpadding, cellspacing, align,
    valign, border, font), quirks mode for pages without a doctype, <center>
12. **SVG** ✅ own renderer: paths (all commands incl. arcs), rect/circle/ellipse/line/
    polyline/polygon, g, use/symbol, viewBox + preserveAspectRatio, transforms, fill/
    stroke/opacity, fill-rule, currentColor, CSS styling; inline and as image files,
    re-rendered sharply at their displayed size

13. **Browser UI** ✅ tabs (background loading per tab, middle-click to open links in
    new tabs, reopen closed tabs), find in page with highlighted matches, config file
    (home page, search engine, theme, window size, scroll speed), session restore,
    light and dark themes

14. **Forms & cookies** ✅ text fields, passwords, textareas, checkboxes, radio groups,
    selects with a dropdown, labels, buttons, reset, Tab focus, focus ring, placeholders,
    maxlength; submission per the HTML standard (entry list, implicit submission,
    submitter, formaction/formmethod/formtarget, urlencoded and multipart, GET and POST
    with Origin/Referer); POST redirects (303 → GET); cookies per RFC 6265 (domain/host-
    only, path, Expires/Max-Age, Secure, HttpOnly), shared by tabs and saved to disk

15. **Visual CSS** ✅ ::before/::after (content strings, attr(), quotes), border-radius
    (rounded backgrounds, borders, images and overflow clips), box-shadow with blur and
    spread, linear/radial/repeating gradients, translate transforms, :hover (restyles
    only the hovered subtree, repaint or relayout as needed), position: sticky,
    text-overflow: ellipsis, letter-spacing, word-spacing, list-style-position: inside

16. **Text** ✅ shaping with HarfBuzz (kerning, ligatures, Arabic, Indic, Thai), font
    fallback for characters the font lacks, color emoji (sequences, skin tones, flags),
    web fonts from @font-face (WOFF2, WOFF, TTF/OTF; weight ranges, unicode-range),
    text selection by dragging or double-click, select all and copy

17. **Browser features** ✅ zoom (re-rendered, not stretched), sharp high-DPI rendering
    of pages and Vireo's own UI, saved history with about:history, bookmarks (star,
    about:bookmarks, start page), address bar suggestions, downloads streamed to disk
    with progress (download bar, about:downloads, cancel, show in folder), images
    opened on their own

18. **Speed** ✅ kept-alive connections (8 Wikipedia pages 1.5 s -> 0.6 s), a disk
    HTTP cache with revalidation (second visits 2-8x faster), no more exponential
    layout on nested tables (Wikipedia "Bird": 173 s -> 0.4 s), an ancestor Bloom
    filter and layered CSS variables (GitHub styling 551 -> 125 ms), styled trees
    3.4x smaller (shared inherited properties), lighter font caches

19. **JavaScript** ✅ run by QuickJS-ng (modern JavaScript, small and
    fast to build); Vireo's DOM on top: inline and external scripts in order,
    document/elements/text (querying, traversal, changes, innerHTML, attributes,
    classList, dataset, style, form values, layout answers), events (listeners,
    on* handlers and attributes, bubbling, preventDefault; clicks, typing, submit,
    DOMContentLoaded, load), timers (setTimeout/setInterval, requestAnimationFrame
    at up to 30 fps; background tabs once a second), location/navigation, storage,
    URL, matchMedia, observers, fetch and XMLHttpRequest (background threads; same-
    origin rules and CORS with preflights, cookies only where allowed; requests made
    while loading get 3 seconds before the first render), module scripts (import
    maps, import.meta, top-level await; each module's imports download in parallel,
    import() in the background; nomodule scripts are skipped), custom element
    registry (no upgrades: server-rendered markup stays). localStorage is kept per
    site in ~/.local/share/vireo/storage/ (5 MB a site; not kept when cookies are
    off). About 2 MB more memory per page

### Next, in order

Nothing left on the roadmap after JavaScript; see the gaps below.

### Known gaps in what's done

- **Networking**: HTTP/2, proxies, Brotli, encodings beyond UTF-8 and windows-1252.
- **CSS**: :nth-child/:is/:where/:has, @import.
- **Speed**: HTTP/2, incremental layout (any change lays out the whole page),
  stylesheets parsed lazily, Brotli; on big sites the parsed CSS is the biggest
  piece of memory (GitHub: 3.3 MB of CSS -> 14 MB of rules).
- **Layout**: subgrid, grid-auto-flow: column/dense, table-layout: fixed, collapsed
  table borders, running CSS animations (only their end state is shown),
  parent/child margin collapsing.
- **Paint**: animated GIFs, partial opacity on images, CSS masks; scale/rotate/skew
  transforms, inset box-shadows, per-side colors on rounded borders, conic gradients,
  sticky with bottom/left/right, :hover with sibling combinators (`:hover + x`).
- **Browser features**: resuming downloads, per-site zoom, bookmark folders and
  editing titles, @media rules re-checked after zooming, a PDF viewer.
- **Text**: right-to-left line order (bidi; Arabic and Hebrew words come out left to
  right), vertical text, hyphenation, fonts for non-Latin unicode-range subsets,
  font-display, selection inside form fields, triple-click, auto-scroll while dragging.
- **SVG**: text, real gradients and patterns, clip paths, masks, filters, dashes,
  miter joins.
- **HTML parser**: table/select insertion modes (no implied `<tbody>`), the adoption
  agency algorithm for misnested formatting tags, foster parenting, `<template>`,
  and the full named character reference table.

## License

Vireo is released under the [MIT License](LICENSE).
