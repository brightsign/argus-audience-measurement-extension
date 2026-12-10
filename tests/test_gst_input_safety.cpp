// Tests for pen-test finding D.26.02: configuration values must not be able to
// inject GStreamer pipeline syntax.
#include <gtest/gtest.h>
#include "input/gst_input_safety.h"

using gst_input_safety::validate_gst_quoted_path;
using gst_input_safety::validate_rtsp_url;

TEST(GstInputSafety, AcceptsOrdinaryRtspUrls) {
    EXPECT_TRUE(validate_rtsp_url("rtsp://192.168.0.100:8554/live"));
    EXPECT_TRUE(validate_rtsp_url("rtsp://user:p%21ss@cam.local:554/stream1"));
    EXPECT_TRUE(validate_rtsp_url("rtsps://cam.example.com/h264?channel=1&subtype=0"));
    EXPECT_TRUE(validate_rtsp_url("RTSP://10.0.0.5/Streaming/Channels/101"));
    EXPECT_TRUE(validate_rtsp_url("rtsp://[fe80::1]:554/live"));
}

TEST(GstInputSafety, RejectsPenTestPayload) {
    std::string why;
    EXPECT_FALSE(validate_rtsp_url(
        "rtsp://127.0.0.1/x filesrc location=/etc/shadow ! filesink location=/tmp/proof rtspsrc",
        &why));
    EXPECT_FALSE(why.empty());
}

TEST(GstInputSafety, RejectsPipelineMetacharacters) {
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x!filesink"));         // link operator, no spaces
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x\tfilesrc"));         // tab as separator
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x\nfilesrc"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x\"y"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x'y"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x\\y"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x`y"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/x;y"));
    EXPECT_FALSE(validate_rtsp_url(std::string("rtsp://h/x\0y", 12)));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/caf\xc3\xa9"));         // non-ASCII
}

TEST(GstInputSafety, RejectsWrongSchemeOrShape) {
    EXPECT_FALSE(validate_rtsp_url(""));
    EXPECT_FALSE(validate_rtsp_url("rtsp://"));
    EXPECT_FALSE(validate_rtsp_url("rtsp:///path"));
    EXPECT_FALSE(validate_rtsp_url("http://cam/live"));
    EXPECT_FALSE(validate_rtsp_url("file:///etc/shadow"));
    EXPECT_FALSE(validate_rtsp_url("filesrc location=/etc/shadow"));
    EXPECT_FALSE(validate_rtsp_url(" rtsp://h/x"));
    EXPECT_FALSE(validate_rtsp_url("rtsp://h/" + std::string(3000, 'a')));
}

TEST(GstInputSafety, AcceptsOrdinaryFilePaths) {
    EXPECT_TRUE(validate_gst_quoted_path("/storage/sd/test.mp4"));
    EXPECT_TRUE(validate_gst_quoted_path("/storage/sd/my videos/lobby (1).mkv"));
}

TEST(GstInputSafety, RejectsFilePathBreakouts) {
    EXPECT_FALSE(validate_gst_quoted_path(""));
    // Closing the quote would let the rest become pipeline syntax.
    EXPECT_FALSE(validate_gst_quoted_path(
        "/x.mp4\" ! filesink location=/proc/sys/kernel/hotplug filesrc location=\"/y"));
    EXPECT_FALSE(validate_gst_quoted_path("/x\\\".mp4"));
    // OpenCV CAP_ANY treats a name containing '!' as a pipeline.
    EXPECT_FALSE(validate_gst_quoted_path("filesrc location=/etc/shadow ! filesink location=/tmp/p"));
    EXPECT_FALSE(validate_gst_quoted_path("/x\n.mp4"));
    EXPECT_FALSE(validate_gst_quoted_path(std::string(3000, 'a')));
}

using gst_input_safety::redact_url_credentials;

TEST(GstInputSafety, RedactsUserinfo) {
    EXPECT_EQ(redact_url_credentials("rtsp://admin:S3cret@192.168.0.10:554/stream1"),
              "rtsp://***@192.168.0.10:554/stream1");
    EXPECT_EQ(redact_url_credentials("rtsp://user@cam.local/live"), "rtsp://***@cam.local/live");
    // Password containing '@': everything up to the last '@' of the authority is userinfo.
    EXPECT_EQ(redact_url_credentials("rtsp://u:p@ss@host/x"), "rtsp://***@host/x");
    EXPECT_EQ(redact_url_credentials("rtsps://a:b@host"), "rtsps://***@host");
}

TEST(GstInputSafety, RedactsCredentialQueryParams) {
    EXPECT_EQ(redact_url_credentials("rtsp://h/cam?channel=1&user=admin&Password=x&subtype=0"),
              "rtsp://h/cam?channel=1&user=***&Password=***&subtype=0");
    EXPECT_EQ(redact_url_credentials("rtsp://h/live?token=abc#frag"), "rtsp://h/live?token=***#frag");
}

TEST(GstInputSafety, LeavesNonSecretValuesAlone) {
    EXPECT_EQ(redact_url_credentials("rtsp://192.168.0.100:8554/live"), "rtsp://192.168.0.100:8554/live");
    EXPECT_EQ(redact_url_credentials("rtsp://h/p@th"), "rtsp://h/p@th");  // '@' in path is not userinfo
    EXPECT_EQ(redact_url_credentials("/dev/video0"), "/dev/video0");
    EXPECT_EQ(redact_url_credentials("/storage/sd/a@b.mp4"), "/storage/sd/a@b.mp4");
    EXPECT_EQ(redact_url_credentials(""), "");
}
