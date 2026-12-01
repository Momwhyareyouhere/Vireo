#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "talon/net/Http.h"

// Downloads: which responses are saved instead of shown, and where.
namespace vireo {

// Saved rather than displayed: "Content-Disposition: attachment", or a type
// Vireo can't show (archives, PDFs, programs, ...).
bool shouldDownload(const talon::net::Response& head);

// A safe file name for the response: from Content-Disposition, else the
// URL's last path segment, else "download".
std::string downloadFileName(const talon::net::Response& head);

// `dir/name`, or "name (1).ext", "name (2).ext"... if that's taken.
std::filesystem::path uniquePath(const std::filesystem::path& dir, const std::string& name);

// The config's download_dir, else $XDG_DOWNLOAD_DIR, the user-dirs.dirs
// entry, or ~/Downloads.
std::filesystem::path downloadDirectory(const std::string& configured);

// "512 bytes", "3.4 KB", "12.0 MB", "1.25 GB"
std::string formatBytes(uint64_t bytes);

// One download, shared by the thread writing it and the window showing it.
struct Download {
    enum class State { Running, Done, Failed, Cancelled };
    int id = 0;
    std::string name;
    std::filesystem::path path;
    std::string url;
    std::atomic<uint64_t> received { 0 };
    std::atomic<int64_t> total { -1 }; // -1: unknown
    std::atomic<State> state { State::Running };
    std::mutex mutex;
    std::string error; // Failed: why (guarded by mutex)

    std::string status(); // "3.1 MB of 10.0 MB", "Done, 10.0 MB", "Failed: ..."
};

// about:downloads
std::string downloadsPage(const std::vector<Download*>& downloads);

} // namespace vireo
