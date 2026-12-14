# Camera Requirements for Argus

This page answers questions such as *"What camera can we use for the AI functions on the
XS156/XT5?"* and *"Can we use any 720p USB camera?"*

**Short answer:** use a standard **USB Video Class (UVC)** camera that needs no
proprietary driver. MJPEG at 640×480 and/or 1280×720, 25–30 fps, is **preferred**.
Cameras that offer only YUYV, or only VGA (640×480), also meet the minimum requirements.
720p cameras are suitable. **1080p, 2K and 4K UVC cameras are also suitable** as long as
they offer the capture mode Argus requests. Argus captures at the resolution set in its
configuration, not at the camera's maximum. We have used the Logitech C270 and C920 in
development. Validate the specific camera model, capture mode and frame rate on the
target player before production deployment.

> **Scope:** this page covers **Argus** (the audience-measurement extension) only. See
> [Argus and other BrightSign AI applications](#argus-and-other-brightsign-ai-applications).
>
> **Applies to:** Argus `main` at commit `ca00cdc` (after release 0.7.0). Behaviour
> described here was checked against that source code. See the
> [validation matrix](#validation-matrix) for what has been tested on hardware.

---

## Contents

- [Summary of requirements](#summary-of-requirements)
- [Four different "resolutions"](#four-different-resolutions)
- [How Argus captures and processes video](#how-argus-captures-and-processes-video)
- [Are higher-resolution cameras better?](#are-higher-resolution-cameras-better)
- [Requirements in detail](#requirements-in-detail)
- [Field of view and distance](#field-of-view-and-distance)
- [Placement and lighting](#placement-and-lighting)
- [Supported players](#supported-players)
- [Validation matrix](#validation-matrix)
- [Checking a camera's datasheet](#checking-a-cameras-datasheet)
- [Checking a camera on a player](#checking-a-camera-on-a-player)
- [Hot-plug, multiple cameras and recovery](#hot-plug-multiple-cameras-and-recovery)
- [IP cameras (RTSP)](#ip-cameras-rtsp)
- [Network security of Argus services](#network-security-of-argus-services)
- [Argus and other BrightSign AI applications](#argus-and-other-brightsign-ai-applications)
- [FAQ](#faq)

---

## Summary of requirements

**Minimum** means what Argus needs to open and use the camera at all. **Recommended**
means what we suggest for good results in a typical signage installation.

| Item | Minimum (supported) | Recommended | Notes |
|------|---------------------|-------------|-------|
| **Device class** | USB Video Class (UVC) | UVC | Players use the standard Linux `uvcvideo` driver. Vendor drivers or SDKs can't be installed. |
| **Interface** | USB 2.0 (USB 3.x cameras must also work in USB 2.0 mode) | USB 2.0 or later | |
| **Pixel format** | MJPEG **or** YUYV | **MJPEG** (preferred) | Argus asks for MJPEG first and falls back to YUYV. No other format is decoded. |
| **Capture mode** | A mode matching the requested size: 640×480 by default | 640×480 and 1280×720 | Set with `input.usb.width` / `input.usb.height`. A VGA-only camera meets the minimum. |
| **Frame rate** | Any rate the camera grants (lower rates reduce tracking quality) | **25–30 fps** in the chosen mode | Check the frame rate for that exact format and size, not the headline figure. |
| **Camera maximum resolution** | 640×480 | 720p or higher | 1080p, 2K and 4K are fine; see [Are higher-resolution cameras better?](#are-higher-resolution-cameras-better) |
| **Field of view** | No limit | About 50°–75° horizontal for typical signage | Wide-angle lenses make faces small. See [Field of view and distance](#field-of-view-and-distance). |
| **Power** | USB bus-powered | ≤ 500 mA (conservative guideline) | See [Power and cabling](#power-and-cabling). |
| **Audio** | Not required | Not required | A built-in microphone does no harm; Argus doesn't use it. |

---

## Four different "resolutions"

"Resolution" means four different things in a camera discussion. Keeping them apart avoids
most of the confusion.

| Term | What it is | In Argus |
|------|------------|----------|
| **Camera maximum resolution** | The largest mode the camera offers (the number on the box, e.g. 1080p or 4K). | Not used directly. Only matters if it is also the requested mode. |
| **Requested capture resolution** | The width, height and frame rate Argus asks the camera for. | `input.usb.width` × `input.usb.height` @ `input.usb.fps`. Default **640×480 @ 30 fps** (shipped `config.json` and code defaults). |
| **Negotiated capture resolution** | The mode the camera's driver actually grants. If the request isn't supported, V4L2 may substitute the nearest mode it has, or reject the request. | Logged by Argus at start-up (see [Checking a camera on a player](#checking-a-camera-on-a-player)). This is what Argus really processes. |
| **AI model input resolution** | The fixed image size each neural network accepts. | RetinaFace (faces): **320×320**. YOLOX (people): **640×640**. Each frame is scaled down to these sizes. |

---

## How Argus captures and processes video

This is the USB capture path in the current source (`src/input/input_usb.cpp` and
`src/orchestration/inference_worker.cpp`):

1. **Select the device.** With `"input_source": "usb"`, Argus scans `/dev/video*` in name
   order and uses the first node that reports video capture and streaming. Metadata-only
   nodes that UVC cameras also create are skipped.
2. **Log the camera's modes.** Argus lists every format, size and frame rate the camera
   offers (log lines starting `v4l2 probe:`).
3. **Request a format and size.** Argus requests **MJPEG** at `input.usb.width` ×
   `input.usb.height`. If the driver returns a different pixel format (the camera has no
   MJPEG), Argus requests **YUYV** at the same size instead. The driver may adjust the
   size to the nearest mode it supports. If the driver rejects the request, or grants
   neither MJPEG nor YUYV, the source is marked broken and Argus retries later.
4. **Request the frame rate before streaming starts.** Argus sets `input.usb.fps`, then
   reads back and logs the rate the driver agreed to. Setting it before streaming starts
   is deliberate: some UVC cameras otherwise lock to a low default rate such as 5 fps.
5. **Decode on the CPU.** MJPEG frames are decoded with OpenCV (`cv::imdecode`); YUYV
   frames are colour-converted. The full negotiated frame is kept.
6. **Scale for each model, preserving aspect ratio.** Each inference worker scales the
   frame to its model's input size using **letterboxing**: the image is shrunk to fit
   and the remaining area is padded with black. There is no stretching and no cropping.
   For example, a 1280×720 frame becomes 320×180 inside the 320×320 face-model input,
   and 640×360 inside the 640×640 person-model input. Scaling uses the RGA hardware
   scaler, with a CPU fallback.
7. **Detect, track and estimate gaze**, then map results back to camera coordinates.

The `input.usb.width`, `input.usb.height` and `input.usb.fps` settings **are honoured**
when the input comes from `config.json` (the default `"input_source_priority": "config"`).
They are **not** applied when the input is chosen by the BrightSign registry
`video-device` value or the `--input` command-line option with a `usb` token. Those paths
always request 640×480 @ 30 fps.

---

## Are higher-resolution cameras better?

**They are compatible. With the current models, a significant detection improvement is
unlikely, and none has been validated.**

- **Compatible:** a 1080p, 2K or 4K UVC camera works with Argus as long as it offers
  MJPEG (or YUYV) at the requested capture size. Almost all do.
- **Little extra detail reaches the models:** every frame is letterboxed down to
  320×320 (faces) and 640×640 (people). A face that covers 12 px in the model input
  covers about the same number of pixels whether the camera captured at 720p or 4K.
  Scaling down from a sharper, less noisy source can improve the model input slightly,
  but we haven't measured that effect with Argus. The **lens field of view** and the
  **viewing distance** have a much larger effect (see below).
- **Higher capture resolutions add processing load:** a 1920×1080 frame has
  **6.75 times as many pixels** as a 640×480 frame. MJPEG frames are decoded on the CPU,
  and more pixels per frame means more decode and scaling work. The actual increase
  depends on the camera's JPEG encoding and hasn't been measured with Argus.
- **A better camera can still help.** Higher-end cameras often have better sensors,
  optics, low-light performance, HDR/WDR and exposure control. These improve the
  scaled-down image even at the same capture size.

Recommendation: choose a camera for **UVC compliance, MJPEG 640×480/720p at 30 fps, the
right field of view and good low-light/HDR behaviour**, not for its maximum resolution.
**1080p capture (1920×1080) has been validated as working** on an XT5 with a Logitech
C920 (see the [validation matrix](#validation-matrix)). Detection accuracy and CPU load
at 1080p haven't been measured against 640×480 or 720p. Capture above 1080p (2K, 4K)
hasn't been validated.

---

## Requirements in detail

### USB Video Class (UVC)

UVC is the standard USB protocol for video devices. Nearly all USB webcams support it. A UVC
camera appears as `/dev/videoN` as soon as it is plugged in, with nothing to install.
Cameras that need their own driver or SDK (some depth, thermal, machine-vision or
"industrial" cameras) won't work unless they also offer a plain UVC mode. In datasheets,
look for **"UVC"**, **"Video Class Compliant: Yes"** or **"driver-free"**.

### MJPEG vs YUYV

USB 2.0 can't carry uncompressed (YUYV) high-resolution video at full frame rate.
YUYV at 1280×720 and 30 fps needs about 55 MB/s, more than USB 2.0 delivers in practice.
That's why datasheets typically list YUYV at 720p as **5–10 fps**, and the same camera
manages **30 fps** only in MJPEG. YUYV at 640×480 often does reach 30 fps.

Argus prefers MJPEG and falls back to YUYV automatically. A YUYV-only camera works, but
often at a lower frame rate. That hurts tracking and dwell/gaze timing.

### Capture mode and frame rate

- Recommended: the camera offers the requested size, normally **640×480** (default) or
  **1280×720**, at **25–30 fps** in MJPEG.
- If it doesn't, V4L2 may negotiate a different mode, usually the nearest size, format
  or frame rate the camera supports, or it may reject the request. Always check the
  [negotiated mode](#checking-a-camera-on-a-player) in the log.
- On many 16:9 cameras, 4:3 modes such as 640×480 **crop the sides of the sensor**,
  which narrows the field of view. If you need the full width, request a 16:9 mode such
  as 1280×720.
- `target_fps` in the config can limit how often inference runs. The camera should
  deliver at least that rate.

### Power and cabling

- Bus-powered. Choosing a camera that draws **≤ 500 mA** is a conservative
  compatibility guideline: 500 mA is the USB 2.0 default for one port, so such a camera
  should work on any port. Some player ports may supply more. Check the player's
  hardware specification before choosing a higher-power camera, and avoid sharing a port
  through an unpowered hub. Most webcams draw 100–250 mA.
- Keep USB cables ≤ 5 m (the USB 2.0 limit). Use an active extension, or an IP camera,
  for longer runs.
- Board-level camera modules with a header connector need an adapter wired as a standard
  USB 2.0 device (5 V, D+, D−, GND).

---

## Field of view and distance

Face detection runs on a **320×320** input. For a landscape camera image, the full image
width is scaled to 320 px, so the horizontal field of view (HFOV) decides how many pixels a
face gets at a given distance:

```
face width (px) ≈ 320 × face width (m) / (2 × distance (m) × tan(HFOV / 2))
```

| Lens HFOV | At 2 m | At 3 m | At 5 m | Typical camera |
|-----------|-------:|-------:|-------:|----------------|
| ~48° | ~28 px | ~18 px | ~11 px | Logitech C270 (≈55° diagonal) |
| ~70° | ~17 px | ~11 px | ~7 px | Logitech C920 (≈78° diagonal) |
| ~110° | ~8 px | ~5 px | ~3 px | Wide-angle modules (≈120° diagonal) |

**Assumptions:** adult face width about 15 cm, a landscape (wider-than-tall) capture
mode using the lens's full horizontal field of view, a person near the image centre facing
the camera, and no lens distortion. Wide-angle lenses have barrel distortion that shrinks
faces further near the edges. The HFOV values for the Logitech cameras are derived from
the manufacturer's diagonal figures.

**Indicative guideline:** face detection and gaze estimation become noticeably less
reliable when a face is **below roughly 10 px** across in the 320×320 input. This is a
rule of thumb, not a measured threshold. Validate at your real distances.

In practice:

- **≈ 50°–75° HFOV** suits most signage, with viewers 1–5 m away.
- **≈ 100°+ HFOV (wide-angle)** suits only close audiences (about 2 m or less, e.g.
  kiosks).
- **Beyond about 5 m**, use a narrower lens or an IP camera with optical zoom.

Person detection (YOLOX) uses a 640×640 input and whole bodies, so it reaches further
than face and gaze detection.

---

## Placement and lighting

Argus estimates whether a person is **looking at the camera**, so placement matters as much
as the camera:

- Mount the camera **at the screen**, ideally at the centre of the top or bottom edge, so
  that "looking at the camera" means "looking at the screen".
- Aim at **face height** and keep the downward tilt modest (≲ 15°).
- **Avoid strong backlight** (windows behind the audience). HDR/WDR cameras cope better.
- Make sure faces are **well lit**.
- Keep the camera **fixed**. Vibration hurts tracking.

---

## Supported players

Argus is **built** for three Rockchip SoCs. A build target existing doesn't mean every
player with that SoC has been **validated** for production use. See the
[validation matrix](#validation-matrix) for what has been tested.

| Player | SoC | NPU (Rockchip specification) | Argus build target | Status |
|--------|-----|------------------------------|--------------------|--------|
| XT5 (XT1145, XT2145) | RK3588 | 6 TOPS, 3 cores | `rk3588` | Build target; tested on XT1145 (see matrix) |
| XS156 | RK3576 | 6 TOPS, 2 cores | `rk3576` | Build target; camera use **not yet hardware-validated** |
| LS5 (LS445) | RK3568 | ≈1 TOPS, 1 core | `rk3568` | Build target; not yet validated |
| HS5 | RK3568 | ≈1 TOPS, 1 core | `rk3568` (same build) | Listed in the build guide only. The package metadata names LS445, not HS5. **Not validated** |

The NPU figures are Rockchip's peak ratings for the SoC. The camera requirements on this
page are expected to be the same on all players. Players differ in how many models run
in parallel and in the inference rate.

---

## Validation matrix

**Tested** means run on that hardware with the result recorded. **Expected** means it
should work, based on the code and the UVC/V4L2 standard, but hasn't been validated.

| Player | BrightSign OS | Argus version | Camera / source | Mode | Status |
|--------|---------------|---------------|-----------------|------|--------|
| XT5 (XT1145) | 9.1.139 | `main` @ `d99d108` (Dec 2026) | RTSP IP camera, H.264 | Network stream | **Tested** |
| XT5 (XT1145) | 9.1.139 | `main` @ `9615b2d` (Dec 2026) | V4L2 device `/dev/video1` auto-detected and opened | Not recorded | **Not confirmed**: whether this was a USB camera wasn't recorded |
| Not recorded | Not recorded | Development builds | Logitech C270 | Not recorded | **Tested** in development; record player, OS and mode |
| XT5 (XT1145) | 9.1.139 | Not recorded | Logitech C920 (1080p UVC) | Native 1080p: requested 1920×1080 (`input.usb`). Negotiated pixel format and frame rate: **not recorded** | **Tested**: works. Detection accuracy and CPU load at 1080p not measured |
| XS156 | — | — | Standard UVC camera, MJPEG | 640×480 / 1280×720 @ 30 | **Expected**; not yet validated |
| LS5 / HS5 | — | — | Standard UVC camera, MJPEG | 640×480 @ 30 | **Expected**; not yet validated |
| Any | — | — | 1080p / 2K / 4K UVC camera | Captured at 640×480 or 720p | **Expected** |
| Any | — | — | Native capture above 1080p | 2K / 4K requested in `input.usb` | **Not validated**; not recommended |

Please add a row whenever you test a camera: player model, OS version, Argus commit,
camera model, the negotiated mode from the log, and the result.

---

## Checking a camera's datasheet

| # | Check | What to look for | Must / Should |
|---|-------|------------------|---------------|
| 1 | UVC compliant | "UVC", "Video Class Compliant: Yes", "driver-free" | **Must** |
| 2 | Linux supported | Linux listed (implied by UVC) | **Must** |
| 3 | Pixel format | MJPEG **or** YUYV (YUY2) | **Must** |
| 4 | Capture mode | A mode matching the requested size (640×480 by default) | **Must** |
| 5 | USB 2.0 compatible | "USB 2.0", or USB 3.x with USB 2.0 support | **Must** |
| 6 | Power source | 5 V USB bus-powered | **Must** |
| 7 | Recommended mode | **MJPEG** at 640×480 and/or 1280×720, **25–30 fps** | Should |
| 8 | Power consumption | ≤ 500 mA (conservative compatibility recommendation, not a mandatory limit) | Should |
| 9 | Field of view | HFOV suited to the viewing distance | Should |
| 10 | Low light / HDR/WDR | Needed if there is backlight or dim lighting | Should |
| 11 | Operating temperature | Covers the installation (including enclosure heat) | Should |
| 12 | Connector | Standard USB plug, or a documented USB 2.0 pinout for modules | Should |

Items 1–6 decide whether the camera works at all. Items 7–12 decide how well it works.

---

## Checking a camera on a player

Run these over SSH on the target player.

**1. Is it a UVC device?**

```sh
ls -l /dev/video*
dmesg | grep -i uvc | tail
```

**2. What does the camera offer, and what did Argus negotiate?** Argus logs this
itself, so it works even where `v4l2-ctl` isn't installed. These lines are logged at
**info** level, and the shipped config uses `"log_level": "warn"`. Temporarily set
`"log_level": "info"` in `config.json`, restart Argus, then run:

```sh
grep -hE "v4l2 probe|negotiated pixel format|did not accept MJPEG|usb opened|S_PARM" \
    /tmp/gaze*.log | tail -40
```

The output looks like this:

```
v4l2 probe:   MJPG 1280x720 fps=[30,25,20,15,10,5]
usb: negotiated pixel format 'MJPG' 1280x720
usb opened /dev/video0 (w=1280 h=720 fps=30.0)  [requested 30 fps]
```

`usb opened … fps=` is the **negotiated** frame rate. If it's lower than the requested
rate, or the format is `YUYV`, choose another capture mode or another camera.

**3. If `v4l2-ctl` is available** (it may not be on production builds):

```sh
v4l2-ctl -d /dev/video0 --list-formats-ext   # what the camera offers
v4l2-ctl -d /dev/video0 --get-fmt-video      # current format (while Argus runs)
v4l2-ctl -d /dev/video0 --get-parm           # current frame rate
```

**4. Test with real people** at the real distances and lighting, using the
[dashboard](../README.md#analytics-dashboard) or the MQTT output. Check the far edge of
the viewing area.

**5. Soak test** for at least 24 hours. This catches cameras that drop off the bus,
overheat or drift in exposure.

Set `"log_level"` back to `"warn"` afterwards.

---

## Hot-plug, multiple cameras and recovery

The behaviour below is **expected from source inspection** of the documented commit. It
**hasn't been validated on hardware**.

- **Hot-plug and recovery:** if the camera stops delivering frames or disappears, Argus
  marks the source broken. A supervisor then retries with exponential back-off (starting
  at 250 ms, up to 8 s between attempts) and rescans for a USB camera. Plugging the
  camera back in, or plugging in another one, should resume processing without a
  restart. Until this has been validated, connect the camera before the player boots
  for production.
- **One input per Argus instance (all input types):** the configuration has a single
  input, either a USB camera, an RTSP URL or a file. In the documented commit this
  applies to RTSP as well as USB: one Argus instance processes one stream. Any
  multi-stream results obtained with a different build or set-up don't apply to this
  version.
- **Several USB cameras connected:** Argus uses the first capture-capable `/dev/videoN`
  in name order. Selecting a particular USB camera isn't currently supported:
  `config.json` doesn't read `input.usb_device` (the device is always auto-detected),
  even though [CONFIGURATION.md](CONFIGURATION.md) lists that key. **Connect only one USB
  camera.**

---

## IP cameras (RTSP)

Argus also accepts an RTSP stream, which suits:

- camera runs longer than about 5 m,
- long viewing distances that need a narrow lens or optical zoom,
- sites with existing PoE cameras.

**Codecs:** Argus tries **H.264** with hardware decoding first, then **H.265** with
hardware decoding, then H.264 software decoding, then automatic codec detection. It tries
TCP first and UDP as a fallback. H.264 has been tested on XT5. H.265 is supported in code
but hasn't been validated for this document. Consider a **sub-stream at 720p or lower** to
reduce network and decode load. Because frames are scaled to the model input sizes, a
large accuracy loss is unlikely at 720p (see
[Are higher-resolution cameras better?](#are-higher-resolution-cameras-better)), but
detection accuracy at lower resolutions isn't guaranteed and hasn't been measured.
Validate the chosen stream at the real viewing distances.

### RTSP security and credentials

- Argus accepts only `rtsp://` or `rtsps://` URLs. It validates the URL and passes it to
  GStreamer as a property value, never as pipeline text (security fix D.26.02). It also
  removes the username and password from the URL in its logs and published data.
- **Percent-encode special characters** in the username and password. Argus rejects
  URLs containing spaces, control characters, non-ASCII characters or any of
  `` ! " ' \ ` ; ``, and its error message asks you to percent-encode them. Characters
  that have a meaning in URLs, such as `@`, `:`, `/`, `?`, `#` and `%`, must also be
  encoded, or the URL will be split in the wrong place. For example, a password of
  `p@ss:w!rd` becomes `p%40ss%3Aw%21rd`:
  `rtsp://argus-viewer:p%40ss%3Aw%21rd@<camera-ip>:554/stream`.
  Common encodings: `@` → `%40`, `:` → `%3A`, `/` → `%2F`, `?` → `%3F`, `#` → `%23`,
  `%` → `%25`, `!` → `%21`, space → `%20`.
- The URL, **including any credentials**, is stored in plain text in `config.json` on the
  player's SD card. Treat that file as sensitive.
- Use a **dedicated, view-only camera account** for Argus, never an administrator
  account, and don't reuse its password elsewhere.
- Plain `rtsp://` is unencrypted. Keep cameras and players on an isolated network or
  VLAN. `rtsps://` passes URL validation but hasn't been validated end to end.
- Never paste real camera URLs with credentials into tickets, chat or documents. Use a
  placeholder such as `rtsp://<user>:<password>@<camera-ip>:554/stream`.

See [CONFIGURATION.md](CONFIGURATION.md) for the `rtsp_url` setting.

---

## Network security of Argus services

The camera is not the only thing to consider on a site's network. In the documented
version (`ca00cdc`), Argus runs these services on the player **without authentication**,
listening on all network interfaces:

| Service | Default port | What it exposes |
|---------|-------------|-----------------|
| MQTT broker (Mosquitto) | 1883 (MQTT), 9001 (WebSockets) | Analytics messages. Anonymous clients are allowed, so anyone who can reach the port can subscribe and publish. |
| Dashboard | 20300 | Analytics dashboard (read-only) |
| Live video (image stream server) | 20200, and `/video` through the dashboard | **Live camera images** of the audience |
| Prometheus metrics (`argus-exporter`) | 9101 | Operational and audience metrics |

Until authentication and access control are added (tracked as a follow-up to pen-test
D.26.02):

- Put players on a **trusted, isolated network or VLAN**. Don't expose them directly to
  the internet or to guest/public Wi-Fi.
- Block these ports at the network firewall from anything that doesn't need them.
- Remember that the live video service shows **identifiable images of people**. Check
  the privacy requirements for the site before leaving it reachable.

---

## Argus and other BrightSign AI applications

The requirements above are specific to **Argus**: its capture code (MJPEG/YUYV via V4L2),
its default capture mode (640×480 @ 30 fps), and its models (RetinaFace 320×320 and
YOLOX 640×640).

What carries over to other BrightSign AI applications or extensions:

- **Platform requirements:** UVC compliance, no proprietary drivers, USB 2.0
  compatibility and bus power. These come from BrightSign OS and the Linux UVC driver
  and apply to any application that reads a USB camera.

What does not automatically carry over:

- Pixel formats, capture resolution, frame rate, model input sizes and the
  field-of-view guidance depend on each application's code and models. Check that
  application's own documentation, or validate it on a player, before quoting these
  figures for it.

---

## FAQ

**Can we use any 720p USB camera?**
Any 720p camera that is **UVC compliant** should work. MJPEG at 640×480 and/or 1280×720
at 25–30 fps is recommended. YUYV-only cameras are supported, but often at a reduced
frame rate. Cameras that need their own driver aren't supported. Validate the specific
model before deployment.

**Is 1080p, 2K or 4K better?**
They are compatible. With the current models a significant detection improvement is
unlikely, because frames are scaled to 320×320 and 640×640, and none has been validated.
Choose on field of view, image quality and low-light/HDR behaviour instead. Capture at
1920×1080 has been validated as working on XT5 with a Logitech C920. Capture above
1080p hasn't been validated.

**Can we use a VGA-only (640×480) camera?**
Yes. It meets the minimum requirements, and 640×480 is Argus's default capture size.
A 720p-capable camera is recommended for flexibility.

**What resolution does Argus actually use?**
When the input comes from `config.json` (the default), Argus requests
`input.usb.width` × `input.usb.height` @ `input.usb.fps`, which is **640×480 @ 30 fps by
default**. When the USB input is chosen through the BrightSign registry or the `--input`
command-line option, those settings aren't applied, and Argus currently requests
640×480 @ 30 fps. In both cases the camera may grant a different mode. Check the
`usb opened` log line.

**Does the camera need a microphone?** No. A built-in one does no harm.

**Is a 120° wide-angle camera suitable?**
Only for audiences within about 2 m. At 3 m a face is only about 5 px wide in the
face-model input.

**Can I use two cameras?** Not with one Argus instance in the documented version. It
processes one input (USB or RTSP). Connect only one USB camera.
