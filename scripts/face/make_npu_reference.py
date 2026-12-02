#!/usr/bin/env python3
"""Reference for the XT5 NPU smoke test (docs/FACE_XT5_NPU_SMOKE_PROCEDURE.md): runs the APPROVED YuNet + SFace ONNX models on the approved static evaluation JPEGs on the host and writes
the reference file that src/tools/face_npu_smoke compares the RKNN outputs against.  HOST ONLY.

  make_npu_reference.py --yunet face_detection_yunet_2026may.onnx --sface face_recognition_sface_2021dec.onnx --approvals approvals.json --images DIR --out DIR_OUT
                        [--yunet-rknn Y.rknn --sface-rknn S.rknn --approval-reference TEXT]

GATES (same as host_face_pipeline.py): each ONNX model is loaded only if approvals.json names its exact SHA-256 with approver, reference, date and 'host_evaluation' scope; otherwise exit 3 and no
image is read. Every image must be a JPEG of exactly 640x360 (the display-capture size); anything else is refused (use make_scale_fixtures.py first): the device decodes the SAME bytes.
The YuNet model must run at the device geometry: a dynamic-shape model (2026may) is fed the SAME symmetric 12 px padded 640x384 input as the device (boxes/landmarks mapped back with (v - pad)/scale); a fixed model must be 640x384 (a fixed 640x640 model is refused:
its detections differ from the 640x384 RKNN geometry).

Writes OUT/npu_reference.json (format npu-smoke-reference-v1: per image sha256, every detected face with box, score, 5 landmarks, the quality-gate verdict and the L2-normalised embedding) and
OUT/npu_smoke_manifest.template.json (RKNN paths / hashes left as REPLACE_ME: the operator fills them after the approved conversion; the tool refuses a manifest that still has them)."""
import argparse, json, os, sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "validation"))
import yunet_sface_host as H


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--yunet", required=True); ap.add_argument("--sface", required=True); ap.add_argument("--approvals", required=True)
    ap.add_argument("--images", required=True); ap.add_argument("--out", required=True)
    ap.add_argument("--yunet-rknn", default="REPLACE_ME"); ap.add_argument("--sface-rknn", default="REPLACE_ME"); ap.add_argument("--approval-reference", default="REPLACE_ME")
    a = ap.parse_args(argv)
    try:
        approvals = H.ModelApprovals(a.approvals)
        det = H.YuNetOnnx(a.yunet, approvals, pad="symmetric")      # the device placement: 640x360 centred in 640x384 (12 px zero padding top and bottom)
        emb = H.SFaceOnnx(a.sface, approvals)
    except H.ApprovalError as e:
        print("make_npu_reference: REFUSED: %s" % e, file=sys.stderr); return 3
    if det.fixed and det.in_shape[2:] != [384, 640]:
        print("make_npu_reference: REFUSED: the YuNet model has the fixed input %s; the device geometry is 640x384 (use the dynamic 2026may model or a 640x384 export)" % det.in_shape, file=sys.stderr); return 3
    names = sorted(n for n in os.listdir(a.images) if n.lower().endswith((".jpg", ".jpeg")))
    if not names:
        print("make_npu_reference: no .jpg/.jpeg images in %s" % a.images, file=sys.stderr); return 4
    pipe = H.FacePipeline(det, emb)
    out = {"format": "npu-smoke-reference-v1", "yunet_onnx_sha256": det.identity["sha256"], "sface_onnx_sha256": emb.identity["sha256"], "dim": emb.dim, "detector_mode": det.mode_tag(), "images": []}
    for n in names:
        p = os.path.join(a.images, n)
        raw = open(p, "rb").read()
        if raw[:3] != b"\xff\xd8\xff":
            print("make_npu_reference: %s is not a JPEG" % n, file=sys.stderr); return 4
        img = H.read_image_rgb(p)
        if img.shape[0] != 360 or img.shape[1] != 640:
            print("make_npu_reference: %s is %dx%d; the smoke test needs exactly 640x360 JPEGs" % (n, img.shape[1], img.shape[0]), file=sys.stderr); return 4
        faces = pipe.analyze(img)
        rec = {"file": n, "sha256": H.sha256_file(p), "width": 640, "height": 360, "faces": []}
        for f in faces:
            r = {"box": [int(v) for v in f["box"]], "score": float(f["score"]), "landmarks": [[float(x), float(y)] for x, y in f["landmarks"]], "accepted": bool(f["accepted"]), "reject_reason": f.get("reject_reason", "")}
            if f["accepted"]:
                r["embedding"] = [float(v) for v in f["embedding"]]
            rec["faces"].append(r)
        out["images"].append(rec)
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, "npu_reference.json"), "w") as fh:
        json.dump(out, fh)
    tmpl = {"yunet_rknn": {"path": a.yunet_rknn, "sha256": "REPLACE_ME", "onnx_source_sha256": det.identity["sha256"]},
            "sface_rknn": {"path": a.sface_rknn, "sha256": "REPLACE_ME", "onnx_source_sha256": emb.identity["sha256"]},
            "images_dir": "/storage/sd/npu_smoke/images", "reference": "/storage/sd/npu_smoke/npu_reference.json", "report": "/storage/sd/npu_smoke/npu_smoke_report.json",
            "approval_reference": a.approval_reference, "npu_core": 2, "repeat": 5}
    with open(os.path.join(a.out, "npu_smoke_manifest.template.json"), "w") as fh:
        json.dump(tmpl, fh, indent=2)
    acc = sum(f["accepted"] for r in out["images"] for f in r["faces"])
    print("make_npu_reference: %d image(s), %d accepted face(s) -> %s" % (len(names), acc, a.out))
    if acc < 3:
        print("WARNING: fewer than 3 accepted faces: the device comparison needs at least 3 to evaluate ranking agreement", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
