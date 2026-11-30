# Vireo

A lightweight, fast, hackable web browser, written in C++ with its own engine, **Talon**.
No Chromium, no WebKit, no Gecko.

## Layout

```
src/talon/     the engine (no UI, no platform code)
  dom/         DOM tree: Document, Element, Text, Comment
  html/        HTML tokenizer + tree builder
src/vireo/     the browser application
tests/         engine tests and sample pages
```

## Build

```sh
cmake -B build -G Ninja
cmake --build build
ctest --test-dir build        # run tests
./build/vireo tests/pages/hello.html
./build/vireo --time --quiet some-big-page.html
```

## Roadmap

1. **HTML → DOM** ✅ tokenizer, entities, implied tags, raw text, error recovery
2. **Networking**: URL parser, HTTP/1.1 client, HTTPS (OpenSSL), redirects, cache
3. **CSS**: parser, selectors, cascade & inheritance → styled tree
4. **Layout**: block and inline formatting, text shaping (HarfBuzz + FreeType)
5. **Paint + window**: draw to a window (SDL3), scrolling, clicking links
6. **Browser UI**: address bar, tabs, history, keyboard-first controls, config file
7. **Speed & polish**: images, forms, caching, profiling
8. **JavaScript**: much later

### Known gaps in the HTML parser

Table/select insertion modes (no implied `<tbody>`), the adoption agency algorithm
for misnested formatting tags, foster parenting, SVG/MathML, `<template>`, and the
full named character reference table.
