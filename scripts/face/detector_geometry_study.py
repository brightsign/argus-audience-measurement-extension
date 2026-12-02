#!/usr/bin/env python3
"""Host feasibility study (pure geometry and cost model, NO images, NO model, NO face): how large does a face look to the RetinaFace 320x320 detector and to SFace when the
source is a 640x360 Weston/VOP2 display frame, for the whole-frame letterbox versus native-scale 320x320 tiles?

  detector_geometry_study.py [--screen-w 1280 --screen-h 800] [--min-anchor 16] [--json OUT.json]

Facts used (all from the repository): the stored frame is 640x360 and holds the 1280x800 visible screen scaled by 0.45 into a 576x360 picture; RetinaFace-MobileNet0.25 has
anchors from 16 px (stride 8) to 512 px at a 320x320 input; Argus' letterbox puts a 640x360 frame at scale 0.5 (320x180, y_pad 70); a tile is a native-scale 320x320 window.
It does NOT say how well a real detector finds real faces of those sizes: that needs approved face media. It shows where each strategy cannot work at all and what each costs.
"""
import argparse, json, math

ap = argparse.ArgumentParser(); ap.add_argument("--screen-w", type=int, default=1280); ap.add_argument("--screen-h", type=int, default=800)
ap.add_argument("--min-anchor", type=int, default=16); ap.add_argument("--min-face-px", type=int, default=40); ap.add_argument("--json"); a = ap.parse_args()
STORED_W, STORED_H, PIC_W = 640, 360, 576                       # stored frame, picture width inside it (32 px bars each side)
to_stored = STORED_H / a.screen_h                                # 0.45: screen pixel -> stored-frame pixel
WHOLE = 0.5                                                      # Argus letterbox scale of a 640x360 frame into 320x320
TILE = 1.0                                                       # native scale
rows = []
for face_h in (40, 60, 80, 100, 120, 160, 200, 300, 400):        # face height on the 1280x800 screen, pixels
    st = face_h * to_stored
    rows.append({"screen_px": face_h, "screen_pct_of_height": round(100 * face_h / a.screen_h, 1), "stored_px": round(st, 1), "whole_input_px": round(st * WHOLE, 1), "tile_input_px": round(st * TILE, 1),
                 "meets_min_face_px": st >= a.min_face_px, "whole_ge_min_anchor": st * WHOLE >= a.min_anchor, "tile_ge_min_anchor": st * TILE >= a.min_anchor,
                 "alignment_upsample_to_112": round(112 / max(1.0, 0.9 * st), 2)})   # the aligned 112 px crop covers about 0.9 of the box height
print(f"stored frame {STORED_W}x{STORED_H} = screen {a.screen_w}x{a.screen_h} x {to_stored:.3f}; whole-frame letterbox scale {WHOLE}; tile scale {TILE}")
print(f"{'screen px':>9} {'% height':>8} {'stored px':>9} {'whole in':>9} {'tile in':>8}  >=min_face({a.min_face_px})  whole>=anchor({a.min_anchor})  tile>=anchor  112px upsample")
for r in rows:
    print(f"{r['screen_px']:>9} {r['screen_pct_of_height']:>8} {r['stored_px']:>9} {r['whole_input_px']:>9} {r['tile_input_px']:>8}  {str(r['meets_min_face_px']):>15}  {str(r['whole_ge_min_anchor']):>17}  {str(r['tile_ge_min_anchor']):>12}  {r['alignment_upsample_to_112']:>5}x")
thr_screen_min_face = a.min_face_px / to_stored
thr_whole_anchor = a.min_anchor / WHOLE / to_stored
thr_tile_anchor = a.min_anchor / TILE / to_stored
print()
print(f"smallest face the QUALITY GATE accepts (>= {a.min_face_px} px stored): {thr_screen_min_face:.0f} px on the screen = {100 * thr_screen_min_face / a.screen_h:.1f} % of its height")
print(f"smallest face the detector can possibly propose (anchor {a.min_anchor} px): whole frame {thr_whole_anchor:.0f} px on screen ({100 * thr_whole_anchor / a.screen_h:.1f} %), tiles {thr_tile_anchor:.0f} px ({100 * thr_tile_anchor / a.screen_h:.1f} %)")
print("=> with the default 40 px quality gate the gate, not the detector anchors, is the binding limit in both modes; tiling would only matter for the detector's recall BETWEEN the anchor floor")
print("   and the gate (faces of 16-40 px stored are rejected anyway), i.e. it cannot add usable faces unless the gate is lowered, which is a calibration decision for approved media.")

def tiles(w, h, t, o):
    if w < t or h < t: return 1
    step = max(1, t - o); nx = 1 if w == t else math.ceil((w - t) / step) + 1; ny = 1 if h == t else math.ceil((h - t) / step) + 1
    return nx * ny

print()
print("cost per frame (inferences; NPU time per RetinaFace inference is documented inconsistently in this repository: ~15 ms (docs/multiple-models.md) and ~50 ms (docs/cpp-design.md): NOT measured here)")
cost = []
for name, n in (("whole frame (letterbox)", 1), ("tiles, overlap 0", tiles(STORED_W, STORED_H, 320, 0)), ("tiles, overlap 48", tiles(STORED_W, STORED_H, 320, 48)), ("tiles, overlap 96", tiles(STORED_W, STORED_H, 320, 96))):
    lo, hi = n * 15, n * 50; fpm = 6; duty = fpm * hi / 60000 * 100
    cost.append({"mode": name, "inferences_per_frame": n, "npu_ms_low_high": [lo, hi], "duty_cycle_percent_at_6_frames_per_min_upper": round(duty, 2)})
    print(f"  {name:<26} {n} inference(s)/frame  {lo:>4}-{hi:<4} ms/frame  upper-bound NPU duty at {fpm} frames/min: {duty:.2f} %")
print("  => at the default rate (6 frames/min, display frames only) even 6 tiles are a small duty cycle; cost is not the argument against tiling: recall, border handling and duplicates are.")
if a.json: json.dump({"rows": rows, "cost": cost, "thresholds_screen_px": {"min_face_gate": thr_screen_min_face, "whole_anchor": thr_whole_anchor, "tile_anchor": thr_tile_anchor}}, open(a.json, "w"), indent=1)
