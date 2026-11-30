#pragma once

#include <optional>
#include <string_view>

namespace talon::css {

struct LengthContext {
    float fontSize = 16;               // for em, ex, ch
    float rootFontSize = 16;           // for rem
    std::optional<float> percentBase;  // what 100% is, if known
    float viewportWidth = 1280;        // for vw, vmin, vmax
    float viewportHeight = 720;        // for vh
};

// Resolves a CSS length to px: plain lengths (12px, 1.5em, 50%, 2vw, ...)
// and math functions: calc(), min(), max(), clamp(), with + - * / and
// nesting. Returns nullopt for auto/none/normal, unknown units, or a
// percentage without a base.
std::optional<float> resolveLength(std::string_view value, const LengthContext& context);

} // namespace talon::css
