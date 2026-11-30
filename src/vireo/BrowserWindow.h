#pragma once

#include <string>
#include <vector>

namespace vireo {

// Opens the browser window and runs until it is closed. `inputs` are the
// URLs or files from the command line, one tab each (none: restore the last
// session or open the home page).
int runBrowser(const std::vector<std::string>& inputs);

} // namespace vireo
