#pragma once

// Validation for configuration values that end up in GStreamer pipelines.
//
// Security context (pen-test finding D.26.02): attention_demo runs as root, and
// input.rtsp_url / input.file_path come from the SD-card config.json or the
// registry. They used to be concatenated into a gst_parse_launch() description,
// so a value containing "!" (or a closing quote) added attacker-chosen elements
// such as filesrc/filesink -> arbitrary root file read/write.
//
// The primary fix is structural: RTSP URLs are no longer placed in the pipeline
// string at all; the location is set with g_object_set() after parsing. These
// checks are defence in depth and also cover the file-playback path, where the
// path still goes through a quoted pipeline string inside OpenCV.
//
// No GStreamer dependency, so the checks are unit-testable on the host.

#include <string>

namespace gst_input_safety {

// Longest value we accept for either an RTSP URL or a file path.
constexpr std::size_t kMaxValueLen = 2048;

// Accepts only rtsp:// or rtsps:// URLs (case-insensitive scheme) with a
// non-empty host part, made of printable, non-space ASCII, excluding the
// GStreamer pipeline metacharacters  !  "  '  \  `  and  ;  .
// Characters such as "!" in a password must be percent-encoded (%21).
// On rejection, *reason (if non-null) explains why. Never echoes the URL.
bool validate_rtsp_url(const std::string& url, std::string* reason = nullptr);

// Accepts a media file path that is safe to hand to the file-playback input:
// non-empty, bounded length, no control characters, no double quote or
// backslash (which can end or alter a quoted value in gst_parse_launch
// syntax), and no "!" -- OpenCV's GStreamer backend (reached through CAP_ANY)
// treats any filename containing "!" as a full pipeline description.
bool validate_gst_quoted_path(const std::string& path, std::string* reason = nullptr);

// Returns `url` with credentials removed, for logs and published metadata
// (MQTT "stream" field). Userinfo ("user:pass@") becomes "***@", and the values
// of credential-like query parameters (user, username, pass, password, pwd,
// token, auth, key, secret, sig, signature; case-insensitive) become "***".
// Strings without "://" (device nodes, file paths) are returned unchanged.
std::string redact_url_credentials(const std::string& url);

}  // namespace gst_input_safety
