#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "talon/js/Ast.h"

namespace talon::js {

struct SyntaxError {
    std::string message;
    int line = 0;
};

// Parses a classic script (not a module). Throws SyntaxError.
std::shared_ptr<Program> parse(std::string_view source, std::string name = "script");

} // namespace talon::js
