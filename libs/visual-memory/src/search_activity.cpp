#include "visualmemory/search_activity.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <map>
#include <mutex>

namespace visualmemory {
namespace {

std::mutex g_mu;
std::map<std::string, int>& counts() {
    static std::map<std::string, int> m;
    return m;
}

void touch_marker(const std::string& path) {
    const int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ::futimens(fd, nullptr);                 // refresh mtime even if the file already existed
        ::close(fd);
    }
}

}  // namespace

SearchActivityScope::SearchActivityScope(const std::string& path) : path_(path) {
    if (path_.empty()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    ++counts()[path_];
    touch_marker(path_);
}

SearchActivityScope::~SearchActivityScope() {
    if (path_.empty()) return;
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = counts().find(path_);
    if (it == counts().end()) return;
    if (--it->second <= 0) {
        counts().erase(it);
        ::unlink(path_.c_str());
    }
}

bool search_activity_active(const std::string& path, int64_t stale_ms) {
    if (path.empty()) return false;
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return false;
    const int64_t mtime_ms = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count();
    const int64_t age = now_ms - mtime_ms;
    return age >= -1000 && age <= stale_ms;      // a marker from the far future/past (clock jump) is ignored
}

}  // namespace visualmemory
