/* Argus dashboard: Face Search for BrightSign display frames (Visual Search -> Face search -> BrightSign Display).
   Scope: persisted Weston/VOP2 display frames kept by Proof of Play ONLY. The audience camera is never used, there are no names and no identity
   database. Results are "visually similar faces": candidate matches by face-embedding cosine similarity, not verified identities, and the score is
   not a probability. Vanilla JS; relies on window.VMUI (vm.js) and window.VMObjects (objects.js: frame picker + geometry). All API strings are
   rendered with textContent. Contract: docs/FACE_SEARCH.md. */
(() => {
  "use strict";

  const REASONS = {
    low_detection_score: "the detector is not confident that this is a face",
    face_too_small: "the face is too small in the 640×360 display frame for a reliable embedding",
    not_alignable: "the facial landmarks are missing or implausible, so the face cannot be aligned",
    too_blurred: "the face is too blurred",
    embedding_failed: "the face embedding model failed",
    no_face_in_selection: "no detectable face in the selected region",
  };
  const reasonText = (c) => REASONS[c] || String(c || "").replace(/_/g, " ");
  const fmtSim = (s) => (typeof s === "number" && isFinite(s) ? s.toFixed(3) : "–");
  // "" when the drawn box is usable as a query, else the message shown to the user (the server still decides whether a face is in it).
  function roiProblem(r, nat) {
    if (!r || ![r.x, r.y, r.w, r.h].every((v) => Number.isInteger(v))) return "Selection must use whole pixel values.";
    if (r.w < 1 || r.h < 1 || r.x < 0 || r.y < 0) return "Draw a rectangle around a face.";
    if (r.x + r.w > nat.w || r.y + r.h > nat.h) return "The selection leaves the image.";
    if (r.w < 16 || r.h < 16) return "Selection too small (minimum 16 × 16 px).";
    return "";
  }
  // A session id the dashboard may send as a backfill scope: one exact id (never a pattern) and, when the player has a configured scope, inside it. The server and the indexer repeat this check.
  function sessionInScope(v, cfg) {
    if (typeof v !== "string" || !/^[A-Za-z0-9._:@-]{1,64}$/.test(v)) return false;
    const c = cfg || {};
    return !c.session_scope_enabled || (Array.isArray(c.session_prefixes) && c.session_prefixes.some((p) => typeof p === "string" && p !== "" && v.startsWith(p)));
  }
  const pure = { reasonText, fmtSim, roiProblem, sessionInScope };
  if (typeof module !== "undefined" && module.exports) { module.exports = pure; return; }
  if (!window.VMUI) return;

  const U = window.VMUI, h = U.h, API = U.API, isNum = U.isNum, DASH = U.DASH, fmtInt = U.fmtInt;
  const NOTE = "Face search looks for faces that are visually similar to a face in a stored BrightSign display frame (the Weston/VOP2 output kept by Proof of Play, 640×360). " +
    "It uses a dedicated face-embedding model, not the general image model used by Visual Search. Results are candidate matches: they are not verified identities, " +
    "similarity is not a probability of identity, and no name or person record exists anywhere. The audience camera is never used.";
  const F = { status: null, timer: null, frame: null, nat: { w: 640, h: 360 }, detect: null, sel: null, roi: null, results: null, ctrl: null, busy: false, mounted: false, msg: "", bfMsg: "" };
  const E = {};

  const errText = (status, d) => {
    const code = (d && d.error) || "";
    const M = {
      not_enabled: "Face search is disabled (visual_memory.faces.enabled is false; it is off by default).",
      store_unavailable: "The face index (faces.db) or the display frame store is not available.",
      models_unavailable: "The face models are not available on this player or build.",
      image_expired: "The display frame's JPEG was removed by retention, so faces cannot be read from it.",
      image_missing: "The display frame's JPEG is missing.",
      not_found: "Frame or face not found (it may have been deleted).",
      incompatible_index: "The indexed faces were produced by a different face model, so they cannot be compared with this query.",
      detector_failed: "The face detector failed on this frame.",
      decode_failed: "The frame image could not be decoded.",
      backfill_refused: "A backfill could not be started.",
      scope_required: "Name the one session to index: a backfill never covers every session.",
      unknown_field: "The request contained a field that is not recognised and was refused.",
      session_not_authorised: "That session is outside the indexing scope configured on this player (visual_memory.faces.index_session_prefixes).",
      biometrics_not_approved: "Real face processing is not approved on this player (allow_real_biometrics is false).",
      model_not_approved: "The face model on this player is not on the approved model list.",
    };
    return (M[code] || U.errorMessage(status, d)) + (d && d.message && !(M[code] || "").includes(d.message) ? " " + d.message : "");
  };
  const fmtOff = (ms) => (isNum(ms) ? "+" + (ms / 1000).toFixed(1) + " s into the play" : "offset unknown");
  const fmtUnc = (ms) => (isNum(ms) ? " · ±" + ms + " ms" : " · time unbounded");
  const adText = (x) => "ad " + (x.expected_media_id || DASH) + (x.reported_media_id && x.reported_media_id !== x.expected_media_id ? " (player reported " + x.reported_media_id + ")" : "");
  const qualText = (q) => q ? `${q.face_px} px · sharpness ${isNum(q.sharpness) ? q.sharpness.toFixed(0) : DASH} · detector ${isNum(q.det_score) ? q.det_score.toFixed(2) : DASH}` : "";

  // ---------------------------------------------------------------- index scope panel
  // Owner-set display cut-off (visual_memory.faces.min_similarity_floor): the server never returns hits below it.
  const simFloor = () => { const f = F.status && F.status.config && F.status.config.min_similarity_floor; return isNum(f) && f > 0 ? f : 0; };
  function syncFloor() {
    if (!E.minSim) return;
    const f = simFloor();
    E.minSim.min = f > 0 ? String(f) : "-1";
    if (f > 0) {
      if (!E.minOn.disabled) { E.minOn.checked = true; E.minOn.disabled = true; E.minSim.value = f.toFixed(2); }
      if (Number(E.minSim.value) < f) E.minSim.value = f.toFixed(2);
      E.floorNote.textContent = `Faces with cosine similarity below ${f.toFixed(2)} are not shown (a display cut-off set by the owner; it is not a calibrated recognition threshold).`;
    } else {
      E.minOn.disabled = false; E.floorNote.textContent = "No similarity threshold is calibrated yet, so none is applied unless you set one.";
    }
  }
  async function loadStatus() {
    const r = await U.api("/faces/status");
    if (r.status === 200 && r.data) F.status = r.data; else if (r.status === 401) F.status = { enabled: false, reason: "Access token required." }; else F.status = { enabled: false, reason: errText(r.status, r.data) };
    renderScope(); syncFloor(); updateButtons();
    clearTimeout(F.timer);
    const bf = F.status && F.status.indexer && F.status.indexer.backfill;
    F.timer = setTimeout(loadStatus, bf && (bf.state === "running" || bf.state === "queued") ? 1200 : 10000);
  }
  const row = (k, v, role) => h("div", { class: "vm-kv", "data-role": role || null }, h("span", { class: "muted", text: k }), h("span", { text: v }));

  function renderScope() {
    const box = U.clear(E.scope), s = F.status;
    const head = h("div", { class: "panel-head" }, h("h2", { text: "Index scope" }));
    if (!s) { box.append(h("section", { class: "panel" }, head, h("p", { class: "muted", text: "Loading face search status…" }))); return; }
    const body = h("div", { class: "vm-stack", "data-role": "face-scope" });
    if (!s.enabled) {
      body.append(h("div", { class: "vm-banner warn", "data-role": "face-disabled" }, h("b", { text: "Face search is not enabled. " }), s.reason || "Set visual_memory.faces.enabled in the Argus configuration. It is off by default."));
      box.append(h("section", { class: "panel" }, head, body)); return;
    }
    if (s.backend === "mock") body.append(h("div", { class: "vm-banner warn", "data-role": "face-synthetic" }, h("b", { text: "Synthetic test pipeline. " }), "This build uses a marker-frame detector and a mock embedder for testing the software. Its similarity scores say nothing about real face recognition."));
    if (s.available === false) body.append(h("div", { class: "vm-banner bad", text: "The face index is unavailable: " + (s.reason || "unknown reason") }));
    else if (!s.indexer || s.indexer.running === false) body.append(h("div", { class: "vm-banner warn", "data-role": "face-models-unavailable" }, h("b", { text: "Face models are not available. " }), s.reason || ""));
    if (s.indexer && s.indexer.biometric_blocked) body.append(h("div", { class: "vm-banner bad", "data-role": "face-blocked" }, h("b", { text: "Indexing is blocked. " }), "Real face embeddings are not persisted until visual_memory.faces.allow_real_biometrics is set explicitly."));
    const ix = s.index, ind = s.indexer || {}, df = s.display_frames || {};
    if (ix) {
      body.append(row("Scope", "BrightSign display frames only (Weston/VOP2 output of registered Proof-of-Play sessions)", "face-scope-text"));
      body.append(row("Display frames", `${fmtInt(df.stored)} stored · ${fmtInt(df.with_retained_jpeg)} with a retained JPEG`));
      body.append(row("Frames processed", `${fmtInt(ix.frames_processed)} (${fmtInt(ix.frames_with_faces)} with faces · ${fmtInt(ix.frames_image_unavailable)} JPEG unavailable · ${fmtInt(ix.frames_failed)} failed)`, "face-processed"));
      body.append(row("Faces indexed", `${fmtInt(ix.faces)}${ix.synthetic_faces ? " (" + fmtInt(ix.synthetic_faces) + " synthetic test faces)" : ""}`, "face-indexed"));
      const rr = Object.entries(ix.reject_reasons || {});
      body.append(row("Quality exclusions", rr.length ? rr.map(([k, v]) => `${reasonText(k)}: ${fmtInt(v)}`).join(" · ") + ` (${fmtInt(ix.faces_rejected)} of ${fmtInt(ix.faces_found)} detected faces not indexed)` : "none", "face-exclusions"));
      const m = (ix.models || [])[ix.models.length - 1];
      body.append(row("Model", m ? `${m.detector}${m.detector_mode ? " [" + m.detector_mode + "]" : ""} → ${m.aligner} → ${m.embedder} · ${m.dimension}-d ${m.metric}${m.synthetic ? " · SYNTHETIC" : ""}` : (ind.embedder ? `${ind.detector} → ${ind.aligner} → ${ind.embedder} · ${ind.dimension}-d` : "no model has indexed a face yet"), "face-model"));
      body.append(row("Retention", `face data kept ${s.config.embedding_retention_hours} h; face crop images ${s.config.crop_retention_hours} h`, "face-retention"));
      body.append(row("Quality limits", `face ≥ ${s.config.min_face_px} px · detector ≥ ${s.config.min_det_score} · sharpness ≥ ${s.config.min_sharpness} (provisional, uncalibrated)`));
    }
    if (ind.running) {
      body.append(row("Indexer", `${ind.state}${ind.live_scan ? " · live scan on" : " · backfill only"} · models ${ind.models_loaded ? "loaded" : "not loaded (loaded on demand, released when idle)"}${ind.last_error ? " · last error: " + ind.last_error : ""}`, "face-indexer"));
      const bf = ind.backfill || {}, busy = bf.state === "running" || bf.state === "queued";
      // INDEXING SCOPE: the button indexes the frames of ONE session that the operator names; there is no "index everything" action. The server (and the indexer, per frame)
      // enforce the same rule and the player's configured scope; the checks here only save a round trip.
      const sc = s.config || {}, scopeOn = !!sc.session_scope_enabled, prefixes = sc.session_prefixes || [];
      const sessOk = (v) => sessionInScope(v, sc);
      const r = h("div", { class: "vm-row" });
      const btn = h("button", { class: "vm-btn", type: "button", "data-role": "face-backfill", disabled: busy || !!ind.biometric_blocked || !sessOk(F.bfSession || ""),
        text: busy ? "Indexing…" : "Index this session's frames (at most 50)",
        title: "Bounded backfill of the stored display frames of the one session named here that were not processed yet. Other sessions are never touched.", onclick: async (e) => {
          const sid = F.bfSession || ""; if (!sessOk(sid)) return;
          e.target.disabled = true; F.bfMsg = "";
          const q = await U.api("/faces/backfill", { method: "POST", credentials: "same-origin", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ session_id: sid, limit: 50 }) });
          if (q.status !== 200) F.bfMsg = errText(q.status, q.data);
          loadStatus();
        } });
      const sess = h("input", { type: "text", maxlength: "64", placeholder: scopeOn ? "exact session id, e.g. " + (prefixes[0] || "") + "…" : "exact session id", "aria-label": "Session to index", style: "width:240px", "data-role": "face-backfill-session",
        value: F.bfSession || "", oninput: (e) => { F.bfSession = e.target.value.trim(); btn.disabled = busy || !!ind.biometric_blocked || !sessOk(F.bfSession); } });
      r.append(sess, btn);
      if (busy) r.append(h("button", { class: "vm-btn", type: "button", text: "Cancel", onclick: async () => { await U.api("/faces/backfill/cancel", { method: "POST", credentials: "same-origin" }); loadStatus(); } }));
      body.append(r);
      if (bf.state && bf.state !== "none") body.append(h("p", { class: "muted", "data-role": "face-backfill-state", text: `Backfill ${bf.state}: ${bf.done}/${bf.total} frames, ${bf.indexed} faces indexed, ${bf.failed} failed` + (bf.state === "done" && bf.total === 0 ? " (no unprocessed frame with a retained JPEG)" : "") }));
      body.append(h("p", { class: "muted", "data-role": "face-scope-note", text: scopeOn ? `Indexing scope on this player: only sessions whose id starts with ${prefixes.length ? prefixes.map((p) => "“" + p + "”").join(" or ") : "(nothing is configured: no session is allowed)"}. Live scan, backfill, face detection and search by box all follow it.` : "No indexing scope is configured on this player: any session you name may be indexed. Name one session; there is no action that indexes every session." }));
      if (F.bfMsg) body.append(h("div", { class: "vm-banner bad", text: F.bfMsg }));
    }
    box.append(h("section", { class: "panel" }, head, body));
  }

  // ---------------------------------------------------------------- query: frame, detected faces, drawn ROI
  const selectedBox = () => {
    if (F.sel != null && F.detect && F.detect.faces[F.sel]) { const f = F.detect.faces[F.sel]; return { x: f.box.x, y: f.box.y, w: f.box.w, h: f.box.h, usable: f.status === "usable", face: f }; }
    if (F.roi) return { x: F.roi.x, y: F.roi.y, w: F.roi.w, h: F.roi.h, usable: true, drawn: true };
    return null;
  };
  function updateButtons() {
    if (!E.run) return;
    const ok = !!(F.status && F.status.enabled && F.status.available !== false && F.status.indexer && F.status.indexer.running);
    const b = selectedBox();
    E.pick.disabled = !(F.status && F.status.enabled);
    E.run.disabled = !(ok && F.frame && b && b.usable && !F.busy && !(b.drawn && roiProblem(F.roi, F.nat)));
    E.run.title = !F.frame ? "Select a stored display frame first" : !b ? "Select a detected face or draw a box around one" : b.usable ? "" : "This face was excluded: " + reasonText(b.face.reject_reason);
  }

  async function chooseFrame() {
    if (!window.VMObjects || !window.VMObjects.pickDisplayFrame) { E.queryMsg.textContent = "The frame picker is not loaded."; return; }
    window.VMObjects.pickDisplayFrame((fr) => setFrame(fr));
  }

  async function setFrame(fr) {
    F.frame = fr; F.nat = { w: fr.width || 640, h: fr.height || 360 }; F.detect = null; F.sel = null; F.roi = null; F.results = null; F.msg = "Detecting faces…";
    renderResults(); renderQuery();
    const r = await U.api("/faces/detect", { method: "POST", credentials: "same-origin", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ kind: fr.kind, frame_id: fr.id }) });
    if (F.frame !== fr) return;
    if (r.status === 200 && r.data) { F.detect = r.data; F.msg = ""; if (r.data.image) F.nat = { w: r.data.image.width, h: r.data.image.height }; const first = r.data.faces.findIndex((f) => f.status === "usable"); if (first >= 0) F.sel = first; }
    else { F.detect = null; F.msg = errText(r.status, r.data); }
    renderQuery(); updateButtons();
  }

  function renderQuery() {
    const box = U.clear(E.query);
    const fr = F.frame;
    if (!fr) { box.append(h("p", { class: "muted", text: "Select a stored BrightSign display frame, then choose one of its detected faces (or draw a box around a face)." })); E.queryMsg = h("div"); updateButtons(); return; }
    const nat = F.nat;
    const wrap = h("div", { class: "vm-roi-frame vm-face-stage", "data-role": "face-stage", style: `aspect-ratio:${nat.w} / ${nat.h}`, tabindex: "0", "aria-label": "Display frame. Choose a detected face, or drag to draw a box around a face." });
    wrap.append(U.loadImg(`${API}/display-frames/${fr.kind}/${fr.id}/image`, "display frame " + fr.id, "image", true));
    const drawn = h("div", { class: "vm-face-box drawn", hidden: true, "aria-hidden": "true" });
    const pct = (b) => `left:${b.x / nat.w * 100}%;top:${b.y / nat.h * 100}%;width:${b.w / nat.w * 100}%;height:${b.h / nat.h * 100}%`;
    const faces = (F.detect && F.detect.faces) || [];
    faces.forEach((f) => {
      const usable = f.status === "usable";
      wrap.append(h("button", { type: "button", class: "vm-face-box " + (usable ? "usable" : "rejected") + (F.sel === f.index ? " selected" : ""), "data-face-index": String(f.index), "data-face-status": f.status,
        "aria-label": `Face ${f.index + 1}: ${usable ? "usable" : "excluded, " + reasonText(f.reject_reason)}, ${f.quality.face_px} px`, "aria-pressed": String(F.sel === f.index),
        title: usable ? `Face ${f.index + 1} · ${qualText(f.quality)}` : `Face ${f.index + 1} cannot be used: ${reasonText(f.reject_reason)}`,
        style: pct(f.box), onclick: (e) => { e.stopPropagation(); F.sel = f.index; F.roi = null; renderQuery(); updateButtons(); } }, h("span", { class: "vm-face-tag", text: String(f.index + 1) })));
    });
    wrap.append(drawn);
    const paintDrawn = () => { if (!F.roi || F.sel != null) { drawn.hidden = true; return; } drawn.hidden = false; drawn.style.cssText = pct(F.roi); };
    let drag = null;
    const pt = (e) => { const r = wrap.getBoundingClientRect(); return { x: Math.max(0, Math.min(nat.w, (e.clientX - r.left) / r.width * nat.w)), y: Math.max(0, Math.min(nat.h, (e.clientY - r.top) / r.height * nat.h)) }; };
    wrap.addEventListener("pointerdown", (e) => {
      if (e.target.closest && e.target.closest(".vm-face-box.usable, .vm-face-box.rejected")) return;
      if (e.button != null && e.button !== 0) return;
      e.preventDefault(); try { wrap.setPointerCapture(e.pointerId); } catch (_) {}
      drag = { id: e.pointerId, p0: pt(e) };
    });
    wrap.addEventListener("pointermove", (e) => {
      if (!drag || e.pointerId !== drag.id) return;
      const a = drag.p0, b = pt(e);
      F.roi = { x: Math.floor(Math.min(a.x, b.x)), y: Math.floor(Math.min(a.y, b.y)), w: Math.ceil(Math.abs(b.x - a.x)), h: Math.ceil(Math.abs(b.y - a.y)) };
      F.sel = null; syncFields(); paintDrawn();
    });
    const end = (e) => { if (drag && e.pointerId === drag.id) { drag = null; if (F.roi && F.roi.w < 4 && F.roi.h < 4) F.roi = null; renderQuery(); updateButtons(); } };
    wrap.addEventListener("pointerup", end); wrap.addEventListener("pointercancel", end);

    const num = (k) => h("input", { type: "number", min: "0", step: "1", "aria-label": "Box " + k.toUpperCase(), style: "width:76px", "data-role": "roi-" + k });
    const nx = num("x"), ny = num("y"), nw = num("w"), nh = num("h");
    const syncFields = () => { const b = selectedBox(); [[nx, "x"], [ny, "y"], [nw, "w"], [nh, "h"]].forEach(([el, k]) => { el.value = b ? b[k] : ""; }); };
    [nx, ny, nw, nh].forEach((el) => el.addEventListener("input", () => {
      if ([nx, ny, nw, nh].every((q) => q.value !== "")) { F.roi = { x: Number(nx.value), y: Number(ny.value), w: Number(nw.value), h: Number(nh.value) }; F.sel = null; paintDrawn(); }
      else F.roi = null;
      updateButtons();
    }));
    const clearBtn = h("button", { class: "vm-btn small", type: "button", text: "Clear selection", onclick: () => { F.sel = null; F.roi = null; renderQuery(); updateButtons(); } });
    const d = F.detect;
    const facts = h("div", { class: "vm-stack" },
      h("div", { class: "muted", "data-role": "face-frame-facts" }, `${fr.kind === "checkpoint" ? "Verification checkpoint" : "History sample"} #${fr.id}` + (fr.session_id ? ` · session ${fr.session_id}` : "") + ` · ${adText(fr)} · ${fmtOff(fr.playback_offset_ms)}${fmtUnc(fr.time_uncertainty_ms)}`),
      F.msg ? h("div", { class: "muted", "aria-live": "polite", text: F.msg }) : null,
      (() => { const b = selectedBox(); return b && !b.usable ? h("div", { class: "vm-banner warn", "data-role": "face-selection-excluded", text: `Face ${b.face.index + 1} cannot be searched: ${reasonText(b.face.reject_reason)}${b.face.reject_detail ? " (" + b.face.reject_detail + ")" : ""}. Choose another face or draw a box around a usable one.` }) : null; })(),
      d ? h("div", { "data-role": "face-detect-summary" }, h("b", { text: `${d.counts.detected} face${d.counts.detected === 1 ? "" : "s"} detected` }),
        ` · ${d.counts.usable} usable` + (d.counts.rejected ? ` · ${d.counts.rejected} excluded (` + Object.entries(d.counts.reject_reasons).map(([k, v]) => `${reasonText(k)}: ${v}`).join("; ") + ")" : "") +
        (d.indexed_faces ? ` · ${d.indexed_faces} already in the index` : "")) : null,
      d && d.counts.detected === 0 ? h("div", { class: "vm-banner warn", "data-role": "no-faces", text: "No face was detected in this frame. You can still draw a box around a face; the server will say whether a usable face is in it." }) : null,
      d && d.faces.length ? h("ul", { class: "vm-face-list", "data-role": "face-list" }, ...d.faces.map((f) => h("li", null,
        h("button", { type: "button", class: "vm-btn small" + (F.sel === f.index ? " primary" : ""), "data-face-index": String(f.index), disabled: f.status !== "usable", onclick: () => { F.sel = f.index; F.roi = null; renderQuery(); updateButtons(); },
          text: `Face ${f.index + 1}` }),
        " " + (f.status === "usable" ? qualText(f.quality) : "excluded: " + reasonText(f.reject_reason) + (f.reject_detail ? " (" + f.reject_detail + ")" : ""))))) : null);
    const info = h("div", { class: "vm-row", "data-role": "face-box-fields" }, h("label", null, "X", nx), h("label", null, "Y", ny), h("label", null, "Width", nw), h("label", null, "Height", nh), clearBtn);
    box.append(h("div", { class: "vm-stack" }, wrap, h("p", { class: "muted", style: "margin:2px 0", text: "Click a detected face, or drag on the frame to draw a box around a face. Coordinates are in the stored 640×360 frame." }), facts, info));
    syncFields(); paintDrawn();
  }

  // ---------------------------------------------------------------- search + results
  async function runSearch() {
    const b = selectedBox(); if (!b || !F.frame || F.busy) return;
    F.busy = true; F.msg = ""; E.run.disabled = true; E.spin.hidden = false; E.runMsg.textContent = "Searching…";
    const tf = E.tf.get();
    const body = { kind: F.frame.kind, frame_id: F.frame.id, x: b.x, y: b.y, w: b.w, h: b.h, top_k: Math.max(1, Math.min(50, Number(E.topK.value) || 8)), exclude_query: E.excl.checked };
    if (E.sess.value) body.session_id = E.sess.value;
    if (E.ad.value.trim()) body.expected_media_id = E.ad.value.trim();
    if (E.kind.value) body.source_kind = E.kind.value;
    if (tf.start != null) body.start = tf.start; if (tf.end != null) body.end = tf.end;
    const floor = simFloor();
    if (E.minOn.checked) body.min_similarity = Math.max(floor, Number(E.minSim.value));
    else if (floor > 0) body.min_similarity = floor;
    F.ctrl = new AbortController();
    const r = await U.api("/faces/search", { method: "POST", credentials: "same-origin", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body), signal: F.ctrl.signal });
    F.busy = false; E.spin.hidden = true; E.runMsg.textContent = "";
    F.results = r.status === 200 && r.data ? r.data : { error: errText(r.status, r.data) };
    renderResults(); updateButtons(); loadStatus();
  }

  function hitCard(x, q) {
    const crop = x.crop_url ? U.loadImg(x.crop_url, "face " + x.face_id, "thumb", false) : h("span", { class: "vm-empty", text: x.crop_state === "expired" ? "crop expired" : "no crop" });
    return h("div", { class: "vm-card face-hit", "data-role": "face-hit", "data-face-id": String(x.face_id), tabindex: "0", role: "button", "aria-label": `Visually similar face, similarity ${fmtSim(x.similarity)}. Compare.`,
      onclick: () => openCompare(x, q), onkeydown: (e) => { if (e.key === "Enter" || e.key === " ") { e.preventDefault(); openCompare(x, q); } } },
      h("div", { class: "vm-thumb" }, crop),
      h("div", { class: "meta" },
        h("span", { class: "t", "data-role": "face-sim", title: "Cosine similarity of face embeddings. Not a probability and not an identity verdict.", text: "similarity " + fmtSim(x.similarity) }),
        U.tsEl(x.capture_utc_ms, "t"),
        h("span", { class: "muted", text: `${x.kind === "checkpoint" ? "checkpoint" : "history"} #${x.frame_id} · session ${x.session_id || DASH}` }),
        h("span", { class: "muted", text: `${adText(x)} · ${fmtOff(x.playback_offset_ms)}${fmtUnc(x.time_uncertainty_ms)}` }),
        h("span", { class: "muted", text: qualText(x.quality) }),
        h("div", { class: "vm-badges" }, x.synthetic ? h("span", { class: "vm-badge warn", text: "synthetic" }) : null,
          x.frame_available === false ? h("span", { class: "vm-badge warn", text: "frame JPEG expired" }) : h("span", { class: "vm-badge ok", text: "frame available" }),
          x.crop_state === "expired" ? h("span", { class: "vm-badge warn", text: "crop expired" }) : null),
        h("div", { class: "vm-row" },
          h("a", { class: "vm-btn small", "data-role": "session-link", href: x.session_link || "#pop", text: "Open Proof-of-Play session", onclick: (e) => e.stopPropagation() }),
          h("button", { class: "vm-btn small", type: "button", "data-role": "face-search-from-hit", text: "Search with this face", onclick: (e) => { e.stopPropagation(); searchByFace(x); } }))));
  }

  async function searchByFace(x) {
    F.busy = true; E.spin.hidden = false; E.runMsg.textContent = "Searching…";
    const r = await U.api("/faces/search", { method: "POST", credentials: "same-origin", headers: { "Content-Type": "application/json" }, body: JSON.stringify({ face_id: x.face_id, top_k: Math.max(1, Math.min(50, Number(E.topK.value) || 8)), exclude_query: E.excl.checked }) });
    F.busy = false; E.spin.hidden = true; E.runMsg.textContent = "";
    F.results = r.status === 200 && r.data ? r.data : { error: errText(r.status, r.data) };
    renderResults(); updateButtons();
  }

  function renderResults() {
    const box = U.clear(E.results), d = F.results;
    if (!d) return;
    const head = h("div", { class: "panel-head" }, h("h2", { text: "Visually similar faces" }));
    if (d.error) { box.append(h("section", { class: "panel" }, head, h("div", { class: "vm-banner bad", "data-role": "face-error", text: d.error }))); return; }
    const body = h("div", { class: "vm-stack", "data-role": "face-results" });
    body.append(h("div", { class: "vm-note", "data-role": "face-label", text: d.label || "" }));
    if (d.synthetic) body.append(h("div", { class: "vm-banner warn", text: "Synthetic test pipeline: these similarities are produced by a mock embedder and say nothing about real face recognition." }));
    if (d.status === "rejected") {
      body.append(h("div", { class: "vm-banner bad", "data-role": "face-rejected" }, h("b", { text: "No search was run. " }), (d.reason_text || reasonText(d.reason)) + (d.detail && d.detail !== d.reason_text ? " (" + d.detail + ")" : "") + ". Choose another face or adjust the box."));
      box.append(h("section", { class: "panel" }, head, body)); return;
    }
    const q = d.query || {}, qface = q.face || {};
    const qcrop = q.type === "indexed_face" ? (qface.crop_url ? U.loadImg(qface.crop_url, "query face", "thumb", false) : null) : (q.crop_url ? h("img", { src: q.crop_url, alt: "Query face crop" }) : null);
    body.append(h("div", { class: "vm-row", "data-role": "face-query-summary" }, h("div", { class: "vm-roi-prev small" }, qcrop || h("span", { class: "muted", text: "query" })),
      h("div", null, h("b", { text: "Query face" }), h("div", { class: "muted", text: q.type === "indexed_face" ? `indexed face #${qface.face_id} · session ${qface.session_id || DASH}` : `${F.frame ? F.frame.kind + " #" + F.frame.id : ""} · ${qualText(qface.quality)}` }),
        h("div", { class: "muted", text: `${fmtInt(d.candidates)} indexed faces compared (of ${fmtInt(d.index_size)}) · ${isNum(d.elapsed_ms) ? d.elapsed_ms.toFixed(1) + " ms" : ""}${d.exclude_query ? " · the query frame's own faces are excluded" : " · the query frame's own faces are included"}` }))));
    if (!d.hits.length) {
      body.append(h("div", { class: "vm-banner warn", "data-role": "face-no-hits", text: d.index_size === 0 ? "The face index is empty. Index some stored display frames first (Index scope above)." : "No similar face matched the filters." }));
    } else {
      const g = h("div", { class: "vm-grid", "data-role": "face-hit-grid" }); d.hits.forEach((x) => g.append(hitCard(x, q))); body.append(g);
    }
    body.append(h("p", { class: "muted", style: "font-size:12px", text: d.note || "" }));
    box.append(h("section", { class: "panel" }, head, body));
  }

  function openCompare(x, q) {
    const qface = (q && q.face) || {};
    const qimg = q && q.type === "indexed_face" ? (qface.crop_url ? U.loadImg(qface.crop_url, "query face", "image", false) : null) : (q && q.crop_url ? h("img", { src: q.crop_url, alt: "Query face crop" }) : null);
    const himg = x.crop_url ? U.loadImg(x.crop_url, "face " + x.face_id, "image", false) : h("span", { class: "vm-empty", text: "The face crop expired; the embedding, box and timestamp are retained." });
    const iw = x.image_width || 640, ih = x.image_height || 360, b = x.box;
    const frame = h("div", { class: "vm-roi-frame", style: `aspect-ratio:${iw} / ${ih}` });
    if (x.frame_available === false) frame.append(h("div", { class: "vm-empty", "data-role": "frame-gone", text: "The display frame JPEG expired (removed by retention); the face crop, box and timestamp are retained." }));
    else { frame.append(U.loadImg(x.frame_image_url, "display frame " + x.frame_id, "image", true));
      frame.append(h("div", { class: "vm-roi-box", style: `left:${b.x / iw * 100}%;top:${b.y / ih * 100}%;width:${b.w / iw * 100}%;height:${b.h / ih * 100}%`, "aria-label": `Face box ${b.x}, ${b.y} · ${b.w} × ${b.h}` })); }
    const body = h("div", { class: "vm-stack", "data-role": "face-compare" },
      h("div", { class: "vm-note", text: "Candidate visually similar face. Not a verified identity; the score is not a probability." }),
      h("div", { class: "vm-row" }, h("div", null, h("h3", { text: "Query" }), h("div", { class: "vm-roi-prev" }, qimg || h("span", { class: "muted", text: "query face" }))),
        h("div", null, h("h3", { text: "Result" }), h("div", { class: "vm-roi-prev" }, himg))),
      h("div", { "data-role": "face-compare-facts" }, h("b", { text: "similarity " + fmtSim(x.similarity) }), h("div", { class: "muted", text: `distance ${fmtSim(x.distance)} · ${qualText(x.quality)}` }),
        h("div", { class: "muted" }, U.tsEl(x.capture_utc_ms, "t"), ` · ${x.kind} #${x.frame_id} · session ${x.session_id || DASH}`), h("div", { class: "muted", text: `${adText(x)} · ${fmtOff(x.playback_offset_ms)}${fmtUnc(x.time_uncertainty_ms)}` }),
        x.synthetic ? h("div", { class: "muted", text: "Synthetic test data." }) : null),
      frame,
      h("div", { class: "vm-row" }, h("a", { class: "vm-btn primary", "data-role": "session-link", href: x.session_link || "#pop", text: "Open Proof-of-Play session", onclick: () => { cm.close(); } }),
        h("button", { class: "vm-btn", type: "button", text: "Search with this face", onclick: () => { cm.close(); searchByFace(x); } })));
    const cm = U.openModal(`Face #${x.face_id} — visually similar (candidate)`, body, { wide: true });
  }

  // ---------------------------------------------------------------- mount
  async function loadSessions() {
    let list = [];
    try { const r = await fetch("/api/pop/sessions?limit=30", { cache: "no-store", credentials: "same-origin" }); const d = r.status === 200 ? await r.json() : null; list = d && Array.isArray(d.sessions) ? d.sessions : []; } catch (_) {}
    list.forEach((x) => E.sess.append(h("option", { value: x.session_id, text: `${x.session_id} · ${x.expected_media_id || ""}` })));
  }

  function mountSearch(slot) {
    if (F.mounted) return; F.mounted = true;
    E.scope = h("div"); E.query = h("div"); E.results = h("div", { "aria-live": "polite" }); E.queryMsg = h("div");
    E.pick = h("button", { class: "vm-btn primary", type: "button", "data-role": "face-pick-frame", text: "Select a stored display frame…", onclick: chooseFrame });
    E.topK = h("input", { type: "number", min: "1", max: "50", step: "1", value: "8", "aria-label": "Top K" });
    E.sess = h("select", { "aria-label": "Proof-of-Play session", "data-role": "face-session-filter" }, h("option", { value: "", text: "all sessions" }));
    E.ad = h("input", { type: "text", maxlength: "64", placeholder: "any", "aria-label": "Advertisement id", style: "width:120px", "data-role": "face-ad-filter" });
    E.kind = h("select", { "aria-label": "Frame role" }, h("option", { value: "", text: "history samples + checkpoints" }), h("option", { value: "history", text: "history samples only" }), h("option", { value: "checkpoint", text: "checkpoints only" }));
    E.tf = U.makeTimeFilter(() => {});
    E.excl = h("input", { type: "checkbox", checked: true, "data-role": "face-exclude-query" });
    E.minOn = h("input", { type: "checkbox" }); E.minSim = h("input", { type: "number", min: "-1", max: "1", step: "0.01", value: "0.50", "aria-label": "Minimum similarity" });
    E.run = h("button", { class: "vm-btn primary", type: "button", "data-role": "face-run", text: "Find visually similar faces", disabled: true, onclick: runSearch });
    E.spin = h("span", { class: "vm-spin", hidden: true }); E.runMsg = h("span", { class: "muted", "aria-live": "polite" });
    slot.append(h("div", { class: "vm-stack", "data-role": "face-search" }, h("div", { class: "vm-note", "data-role": "face-note", text: NOTE }), E.scope,
      h("div", { class: "vm-search-grid" },
        h("div", { class: "panel" }, h("div", { class: "panel-head" }, h("h2", { text: "1. Query face (BrightSign display frame)" })), E.query, h("div", { class: "vm-row", style: "margin-top:10px" }, E.pick)),
        h("div", { class: "panel" }, h("div", { class: "panel-head" }, h("h2", { text: "2. Options" })),
          h("div", { class: "vm-stack" },
            h("div", { class: "vm-row" }, h("label", null, "Top K (1–50)", E.topK), h("label", null, "Session", E.sess), h("label", null, "Advertisement", E.ad), h("label", null, "Frames", E.kind)),
            E.tf.el,
            h("div", { class: "vm-row" }, h("label", { class: "inline" }, E.excl, "Exclude the query frame's own faces"), h("label", { class: "inline" }, E.minOn, "Minimum similarity (off by default)"), E.minSim),
            (E.floorNote = h("p", { class: "muted", style: "font-size:12px", "data-role": "face-floor-note", text: "No similarity threshold is calibrated yet, so none is applied unless you set one." })),
            h("div", { class: "vm-row" }, E.run, E.spin, E.runMsg)))),
      E.results));
    renderQuery(); renderScope(); loadSessions(); loadStatus();
    U.tzSubscribe(() => U.refreshTs(slot));
  }

  window.VMFaces = { mountSearch, reload: () => { if (F.mounted) loadStatus(); }, _pure: pure };
  U.registerFaces(window.VMFaces);
})();
