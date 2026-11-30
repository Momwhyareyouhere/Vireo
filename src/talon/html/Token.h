#pragma once

#include <string>
#include <vector>

#include "talon/dom/Node.h"

namespace talon::html {

struct Token {
    enum class Type { Doctype, StartTag, EndTag, Comment, Character, EndOfFile };

    Type type = Type::EndOfFile;
    std::string name;                         // tag name or doctype name (lowercase)
    std::string data;                         // text for Character and Comment tokens
    std::vector<dom::Attribute> attributes;   // StartTag only
    bool selfClosing = false;                 // the tag ended with "/>"
};

} // namespace talon::html
