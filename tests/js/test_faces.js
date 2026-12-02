// Pure helpers of the Face Search dashboard (dashboard/faces.js). Run: node tests/js/test_faces.js
const assert = require("assert");
const F = require("../../dashboard/faces.js");
const nat = { w: 640, h: 360 };
assert.strictEqual(F.roiProblem({ x: 10, y: 20, w: 100, h: 100 }, nat), "");
assert.ok(F.roiProblem({ x: 10, y: 20, w: 0, h: 100 }, nat), "zero width");
assert.ok(F.roiProblem({ x: -1, y: 20, w: 50, h: 50 }, nat), "negative origin");
assert.ok(F.roiProblem({ x: 600, y: 300, w: 100, h: 100 }, nat), "leaves the image");
assert.ok(F.roiProblem({ x: 1, y: 1, w: 10, h: 10 }, nat), "too small");
assert.ok(F.roiProblem({ x: 1.5, y: 1, w: 50, h: 50 }, nat), "fractional pixels");
assert.ok(F.roiProblem(null, nat));
// every reason code the server can emit has a readable text; unknown codes degrade gracefully
for (const c of ["low_detection_score", "face_too_small", "not_alignable", "too_blurred", "embedding_failed", "no_face_in_selection"]) assert.ok(F.reasonText(c).length > 10 && !/_/.test(F.reasonText(c)), c);
assert.strictEqual(F.reasonText("some_new_reason"), "some new reason");
assert.strictEqual(F.fmtSim(0.97312), "0.973");
assert.strictEqual(F.fmtSim(null), "–");
assert.strictEqual(F.fmtSim(NaN), "–");
// backfill scope helper: one exact, well-formed session id; inside the configured scope when there is one; an enabled scope without usable prefixes admits nothing
assert.strictEqual(F.sessionInScope("synth-b2-1", {}), true);
assert.strictEqual(F.sessionInScope("synth-b2-1", { session_scope_enabled: true, session_prefixes: ["synth-"] }), true);
assert.strictEqual(F.sessionInScope("prod-7", { session_scope_enabled: true, session_prefixes: ["synth-"] }), false);
assert.strictEqual(F.sessionInScope("synth-b2-1", { session_scope_enabled: true, session_prefixes: [] }), false, "scope on, empty list: nothing");
assert.strictEqual(F.sessionInScope("synth-b2-1", { session_scope_enabled: true }), false, "scope on, no list: nothing");
assert.strictEqual(F.sessionInScope("synth-b2-1", { session_scope_enabled: true, session_prefixes: [""] }), false, "an empty prefix admits nothing");
for (const bad of ["", "s*", "a b", "sa;sb", "../x", "x".repeat(65), "%", null, undefined, 7, ["sa"]]) assert.strictEqual(F.sessionInScope(bad, {}), false, "invalid: " + JSON.stringify(bad));
console.log("test_faces.js: all assertions passed");
