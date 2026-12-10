#include "input/gst_input_safety.h"

#include <cctype>
#include <initializer_list>

namespace gst_input_safety {

namespace {

void set_reason(std::string* reason, const char* msg) {
    if (reason) *reason = msg;
}

bool starts_with_ci(const std::string& s, const char* prefix) {
    std::size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (i >= s.size()) return false;
        if (std::tolower(static_cast<unsigned char>(s[i])) != prefix[i]) return false;
    }
    return true;
}

}  // namespace

bool validate_rtsp_url(const std::string& url, std::string* reason) {
    if (url.empty()) {
        set_reason(reason, "RTSP URL is empty");
        return false;
    }
    if (url.size() > kMaxValueLen) {
        set_reason(reason, "RTSP URL is too long");
        return false;
    }

    std::size_t host_start;
    if (starts_with_ci(url, "rtsps://")) {
        host_start = 8;
    } else if (starts_with_ci(url, "rtsp://")) {
        host_start = 7;
    } else {
        set_reason(reason, "RTSP URL must start with rtsp:// or rtsps://");
        return false;
    }
    if (host_start >= url.size() || url[host_start] == '/') {
        set_reason(reason, "RTSP URL has no host");
        return false;
    }

    for (unsigned char c : url) {
        // Printable ASCII only, no space: rejects whitespace (the pipeline
        // token separator), control characters and non-ASCII bytes.
        if (c <= 0x20 || c >= 0x7f) {
            set_reason(reason, "RTSP URL contains whitespace, control or non-ASCII characters");
            return false;
        }
        switch (c) {
            case '!':   // GStreamer link operator
            case '"':   // quoting
            case '\'':
            case '\\':  // escaping
            case '`':
            case ';':
                set_reason(reason,
                           "RTSP URL contains a forbidden character (! \" ' \\ ` ;); "
                           "percent-encode it (e.g. ! -> %21)");
                return false;
            default:
                break;
        }
    }
    return true;
}

bool validate_gst_quoted_path(const std::string& path, std::string* reason) {
    if (path.empty()) {
        set_reason(reason, "file path is empty");
        return false;
    }
    if (path.size() > kMaxValueLen) {
        set_reason(reason, "file path is too long");
        return false;
    }
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7f) {
            set_reason(reason, "file path contains control characters");
            return false;
        }
        if (c == '"' || c == '\\' || c == '!') {
            set_reason(reason, "file path contains a forbidden character (\" \\ or !)");
            return false;
        }
    }
    return true;
}

namespace {

bool is_secret_param(const std::string& key) {
    std::string k;
    k.reserve(key.size());
    for (unsigned char c : key) k.push_back(static_cast<char>(std::tolower(c)));
    for (const char* s : {"user", "username", "pass", "passwd", "password", "pwd",
                          "token", "auth", "key", "secret", "sig", "signature"}) {
        if (k == s) return true;
    }
    return false;
}

}  // namespace

std::string redact_url_credentials(const std::string& url) {
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return url;

    const std::size_t auth_start = scheme_end + 3;
    std::size_t auth_end = url.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos) auth_end = url.size();

    std::string out = url.substr(0, auth_start);
    // userinfo ends at the LAST '@' of the authority (passwords may contain '@').
    const std::size_t at = url.rfind('@', auth_end == 0 ? 0 : auth_end - 1);
    if (at != std::string::npos && at >= auth_start && at < auth_end) {
        out += "***";
        out += url.substr(at, auth_end - at);
    } else {
        out += url.substr(auth_start, auth_end - auth_start);
    }

    if (auth_end >= url.size()) return out;

    const std::size_t q = url.find('?', auth_end);
    if (q == std::string::npos) {
        out += url.substr(auth_end);
        return out;
    }
    const std::size_t frag = url.find('#', q);
    out += url.substr(auth_end, q + 1 - auth_end);  // path + '?'
    const std::string query = url.substr(q + 1, (frag == std::string::npos ? url.size() : frag) - q - 1);

    std::size_t pos = 0;
    bool first = true;
    while (pos <= query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        const std::string part = query.substr(pos, amp - pos);
        if (!first) out += '&';
        first = false;
        const std::size_t eq = part.find('=');
        if (eq != std::string::npos && is_secret_param(part.substr(0, eq))) {
            out += part.substr(0, eq + 1);
            out += "***";
        } else {
            out += part;
        }
        pos = amp + 1;
    }
    if (frag != std::string::npos) out += url.substr(frag);
    return out;
}

}  // namespace gst_input_safety
