#pragma once

#include <string>

namespace vireo {

// Opens the browser window and runs until it is closed. `initialInput` is
// what the user passed on the command line (URL, file or empty).
int runBrowser(const std::string& initialInput);

} // namespace vireo
