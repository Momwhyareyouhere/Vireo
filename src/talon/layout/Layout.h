#pragma once

#include <iosfwd>
#include <memory>
#include <string>
#include <vector>

#include "talon/css/StyleResolver.h"
#include "talon/gfx/Image.h"
#include "talon/layout/Font.h"

namespace talon::layout {

struct Rect {
    float x = 0, y = 0, width = 0, height = 0;
    float right() const { return x + width; }
    float bottom() const { return y + height; }
};

struct Edges {
    float top = 0, right = 0, bottom = 0, left = 0;
};

class LayoutBox;

// A piece of a line: a run of text in one style, or an atomic inline box.
struct Fragment {
    Rect rect;               // text: from ascent to descent; box: its margin box
    float baseline = 0;      // y of the text baseline
    std::string text;
    const css::ComputedStyle* style = nullptr;
    const Font* font = nullptr;
    const dom::Node* node = nullptr; // the text node (links, selection, ...)
    LayoutBox* box = nullptr;        // set for atomic inlines (img, inline-block)
};

struct LineBox {
    Rect rect;
    float available = 0; // width free for this line (less where floats intrude)
    std::vector<Fragment> fragments;
};

// Inline content waiting to be broken into lines.
struct InlineItem {
    enum class Kind { Text, LineBreak, Atomic };
    Kind kind = Kind::Text;
    std::string text;
    const css::ComputedStyle* style = nullptr;
    const dom::Node* node = nullptr;
    std::unique_ptr<LayoutBox> box; // Atomic only
};

class LayoutBox {
public:
    // Block: a block container (div, p, ...) holding block children.
    // InlineRun: an anonymous block holding inline content, laid out as lines.
    enum class Kind { Block, InlineRun };

    Kind kind = Kind::Block;
    const css::StyledNode* styled = nullptr;   // null for InlineRun
    const css::ComputedStyle* style = nullptr; // InlineRun uses its parent's
    bool atomic = false;                       // inline-block, table-cell, replaced inline
    bool replaced = false;                     // img, input, svg, ... (no laid-out children)
    bool anonymous = false;                    // a wrapper box with no element (e.g. text in a flex container)
    bool outOfFlow = false;                    // position: absolute or fixed
    bool fixed = false;                        // position: fixed (stays put when scrolling)
    // Min-/max-content widths, measured once per layout: nested tables
    // measure their cells again and again otherwise (exponential).
    float intrinsicCache[4] = { -1, -1, -1, -1 };

    Rect content;
    Edges margin, border, padding;

    std::vector<std::unique_ptr<LayoutBox>> children; // Block only
    std::vector<InlineItem> items;                    // InlineRun only
    std::vector<LineBox> lines;                       // InlineRun only

    Rect paddingBox() const;
    Rect borderBox() const;
    Rect marginBox() const;
    const dom::Element* element() const;
};

struct Viewport {
    float width = 1280;
    float height = 720;
};

// Decoded images for a page: <img> elements and CSS background images.
class ImageSource {
public:
    virtual ~ImageSource() = default;
    virtual std::shared_ptr<const gfx::Image> image(const dom::Element& img) const = 0;
    virtual std::shared_ptr<const gfx::Image> backgroundImage(std::string_view cssValue) const = 0;
};

// The font a computed style asks for.
FontDescription fontFor(const css::ComputedStyle& style);

// letter-spacing / word-spacing in px (0 for normal).
float letterSpacingOf(const css::ComputedStyle& style, const Viewport& viewport = {});
float wordSpacingOf(const css::ComputedStyle& style, const Viewport& viewport = {});

// A list item's marker: "•", "◦", "▪", "3.", "c.", "iv."...; empty for none.
std::string listMarkerText(std::string_view listStyleType, int number);
// The number of an <li>: its position in the list, counting from <ol start>.
int listItemNumber(const dom::Element& item);

// Builds the box tree for a styled document and lays it out.
std::unique_ptr<LayoutBox> layoutDocument(const css::StyledNode& root, const Viewport& viewport, FontProvider& fonts,
                                          const ImageSource* images = nullptr);

void dumpLayoutTree(const LayoutBox& box, std::ostream& out, int depth = 0);

} // namespace talon::layout
