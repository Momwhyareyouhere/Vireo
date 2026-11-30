#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace talon::text {

void appendUtf8(std::string& out, uint32_t codePoint);

// Maps an encoding label ("latin1", "UTF8", ...) to the encoding Talon will
// decode with: "utf-8", "windows-1252", or "" if the label is unsupported.
std::string normalizeEncodingLabel(std::string_view label);

// Picks the encoding of an HTML document: byte order mark first, then the
// HTTP charset, then <meta charset>, then a guess from the bytes themselves.
std::string detectHtmlEncoding(std::string_view bytes, std::string_view httpCharset = {});

// Converts bytes in `encoding` to valid UTF-8. Invalid sequences become U+FFFD.
std::string decodeToUtf8(std::string_view bytes, std::string_view encoding);

bool isValidUtf8(std::string_view bytes);

} // namespace talon::text
