#pragma once
// Cross-process "a search is running" signal, so the writer can pause its retention deletions while a reader
// searches the same database.
//
// Why: visual_memory.db uses a rollback journal (one writer OR readers at a time). A long expired backlog is
// deleted in back-to-back slices by the writer process (Argus); a search in another process (vm_api_server) then
// waits for its whole busy timeout and fails with "chunks iter error". The searching process holds a
// SearchActivityScope for the duration of a search; the writer checks search_activity_active() between slices
// and skips retention while it is true, then resumes (retention stays pending, nothing is lost).
//
// Mechanism: a marker file on a tmpfs path both processes see (e.g. /tmp). It exists while at least one scope is
// alive in the reading process and is deleted when the last one ends. A marker older than `stale_ms` (reader
// crashed) is ignored, so retention can never be paused forever. An empty path disables the feature.
#include <cstdint>
#include <string>

namespace visualmemory {

inline constexpr const char* kDefaultSearchActivityFile = "/tmp/argus_vm_search_active";
inline constexpr int64_t kDefaultSearchActivityStaleMs = 60'000;

// RAII: marks a search as active in this process (reference counted per process).
class SearchActivityScope {
public:
    explicit SearchActivityScope(const std::string& path);
    ~SearchActivityScope();
    SearchActivityScope(const SearchActivityScope&) = delete;
    SearchActivityScope& operator=(const SearchActivityScope&) = delete;
private:
    std::string path_;
};

// True if the marker exists and was written within the last `stale_ms` milliseconds.
bool search_activity_active(const std::string& path, int64_t stale_ms = kDefaultSearchActivityStaleMs);

}  // namespace visualmemory
