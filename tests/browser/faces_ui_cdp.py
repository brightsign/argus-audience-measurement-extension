#!/usr/bin/env python3
"""Real-browser (Chrome CDP) test of Visual Search -> Face search (BrightSign display frames only).

  faces_ui_cdp.py VM_API_SERVER DASHBOARD_SERVER VM_POP_FIXTURE OUTDIR

Real processes: vm_api_server with the SYNTHETIC face backend (marker-frame detector + mock embedder), the Go dashboard server, headless Chrome. Data: a synthetic
Proof-of-Play store (640x360 Weston-style frames) whose "faces" are coloured squares with a magenta marker frame: NO real face, NO real person and NO third-party
image is used, and the similarities are artefacts of the mock embedder (they test the UI and the data flow, not recognition accuracy).
Checks: mode switch and source, index scope panel, bounded backfill, frame picker reuse, detected face boxes (usable / excluded with reason), selecting a face, drawing an
ROI, explicit rejections, results (crops, scores, timestamps, ad, offset, session links, original frame), exclusion of the query, search by a result, isolation from the
camera, expired frame, disabled and models-unavailable states.
"""
import asyncio, base64, json, os, shutil, signal, subprocess, sys, tempfile, time, urllib.request, websockets
from PIL import Image, ImageDraw, ImageFilter

API_BIN, DASH_BIN, FIXTURE_BIN, OUT = sys.argv[1:5]
os.makedirs(OUT, exist_ok=True)
ROOT_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
API_PORT, DASH_PORT, CDP_PORT = 20723, 20722, 9621
BASE = f"http://127.0.0.1:{DASH_PORT}/"
tmp = tempfile.mkdtemp(prefix="faces_ui_")
CAM, POP = os.path.join(tmp, "cam"), os.path.join(tmp, "pop")
results, logs, procs = [], [], []


def check(name, cond, extra=""):
    results.append(bool(cond)); print(("PASS " if cond else "FAIL ") + name + ((" -- " + str(extra)[:500]) if not cond and extra != "" else ""), flush=True)
    if not cond and logs: print("   console/eval log:", logs[-4:], flush=True)


def start(cmd, log):
    p = subprocess.Popen(cmd, stdout=open(os.path.join(tmp, log), "w"), stderr=subprocess.STDOUT); procs.append(p); return p


def stop(p):
    try:
        p.send_signal(signal.SIGTERM); p.wait(timeout=5)
    except Exception:
        try: p.kill()
        except Exception: pass


PALETTE = [(200, 150, 110), (110, 170, 120), (120, 130, 200), (200, 200, 90), (90, 200, 200), (210, 120, 160)]


def synth_frame(path, faces):
    im = Image.new("RGB", (640, 360), (0, 0, 0)); d = ImageDraw.Draw(im); d.rectangle([80, 0, 559, 359], fill=(90, 90, 100))
    for x, y, size, ident, blur in faces:
        base = PALETTE[ident % 6]; alt = (255 - base[0], 255 - base[1], base[2] // 2); period = 4 + 2 * (ident % 3)
        for yy in range(size):
            for xx in range(size):
                im.putpixel((x + xx, y + yy), base if ((xx // period + yy // (period * 2)) % 2 == 0) else alt)
        d = ImageDraw.Draw(im)
        for fx, fy in ((0.30, 0.38), (0.70, 0.38)):
            r = size * 0.06; cx, cy = x + fx * size, y + fy * size; d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=(15, 15, 15))
        r = size * 0.04; d.ellipse([x + 0.5 * size - r, y + 0.58 * size - r, x + 0.5 * size + r, y + 0.58 * size + r], fill=(60, 40, 40))
        d.line([x + 0.35 * size, y + 0.78 * size, x + 0.65 * size, y + 0.78 * size], fill=(120, 20, 20), width=1)
        if blur:
            box = (x + 5, y + 5, x + size - 5, y + size - 5); im.paste(im.crop(box).filter(ImageFilter.BoxBlur(blur)), box[:2])
        for t in range(4): d.rectangle([x + t, y + t, x + size - 1 - t, y + size - 1 - t], outline=(255, 0, 255))
    im.save(path, quality=92)


def write_cfg(path, faces=True, backend="none", objects=False):
    json.dump({"visual_memory": {"enabled": True, "vector_search_enabled": True, "storage_root": CAM, "stored_width": 640, "stored_height": 360,
                                 "embedding": {"enabled": True, "backend": "rknn", "model_path": "x"},
                                 "objects": {"enabled": objects},
                                 "pop": {"enabled": True, "storage_root": POP, "events_path": os.path.join(tmp, "events.jsonl"), "jobs_dir": os.path.join(tmp, "jobs"), "poll_ms": 100,
                                         "capture_backend": "resilience_grpc", "history": {"enabled": True}},
                                 "faces": {"enabled": faces, "backend": backend, "live_scan": False, "backfill_pause_ms": 20, "housekeeping_interval_s": 0, "min_face_px": 40, "min_det_score": 0.5, "min_sharpness": 8.0}}},
              open(path, "w"))


async def main():
    os.makedirs(CAM); os.makedirs(os.path.join(tmp, "dsp")); os.makedirs(os.path.join(tmp, "jobs")); open(os.path.join(tmp, "events.jsonl"), "w").close()
    now = int(time.time() * 1000); TA, TB = now - 3600000, now - 3000000
    spec = [("sa", 0, [(100, 60, 100, 0, 0), (330, 70, 100, 1, 0)]), ("sa", 1, []), ("sa", 2, [(200, 100, 110, 0, 0)]), ("sa", 3, [(90, 40, 100, 2, 0), (260, 60, 30, 3, 0), (300, 140, 100, 4, 9)]),
            ("sb", 0, [(400, 80, 100, 0, 0), (150, 150, 100, 5, 0)]), ("sb", 1, [(250, 90, 100, 1, 0)])]
    args = [FIXTURE_BIN, "--root", POP, "--session", f"sa:ad-a:ad-a:{TA}", "--session", f"sb:ad-b:ad-a:{TB}"]
    for sid, k, faces in spec:
        f = os.path.join(tmp, "dsp", f"{sid}_{k}.jpg"); synth_frame(f, faces)
        args += ["--hist", f"{sid}:{k}:{(TA if sid == 'sa' else TB) + 500 + k * 1000}:{f}:{'ad-a' if sid == 'sa' else 'ad-b'}"]
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)
    cfg = os.path.join(tmp, "cfg.json"); write_cfg(cfg)       # objects OFF on purpose: face search must not depend on object search
    api = start([API_BIN, "--config", cfg, "--port", str(API_PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--face-backend", "mock", "--status-file", os.path.join(tmp, "st.json")], "api.log")
    start([DASH_BIN, "-port", str(DASH_PORT), "-dir", os.path.join(ROOT_DIR, "dashboard"), "-vm-upstream", f"127.0.0.1:{API_PORT}"], "dash.log")
    time.sleep(2.5)
    start(["/usr/bin/google-chrome", "--headless=new", "--no-sandbox", "--disable-gpu", f"--remote-debugging-port={CDP_PORT}", f"--user-data-dir={OUT}/profile", "--window-size=1440,2600", "about:blank"], "chrome.log")
    time.sleep(2.5)
    tabs = json.load(urllib.request.urlopen(f"http://127.0.0.1:{CDP_PORT}/json"))
    ws_url = [t for t in tabs if t["type"] == "page"][0]["webSocketDebuggerUrl"]
    async with websockets.connect(ws_url, max_size=None) as ws:
        n = 0; pend = {}

        async def reader():
            async for m in ws:
                dd = json.loads(m)
                if "id" in dd and dd["id"] in pend: pend[dd["id"]].set_result(dd)
                elif dd.get("method") == "Runtime.exceptionThrown": logs.append("EXC " + json.dumps(dd["params"]["exceptionDetails"])[:300])
                elif dd.get("method") == "Runtime.consoleAPICalled" and dd["params"]["type"] == "error":
                    logs.append("CONSOLE " + json.dumps([a.get("value", a.get("description")) for a in dd["params"]["args"]])[:300])
        asyncio.create_task(reader())

        async def cmd(method, **p):
            nonlocal n; n += 1; f = asyncio.get_event_loop().create_future(); pend[n] = f
            await ws.send(json.dumps({"id": n, "method": method, "params": p})); r = await f; return r.get("result", r)

        async def ev(js):
            r = await cmd("Runtime.evaluate", expression=js, awaitPromise=True, returnByValue=True)
            if "exceptionDetails" in r: logs.append("EVALERR " + json.dumps(r["exceptionDetails"])[:200] + " :: " + js[:160])
            return r.get("result", {}).get("value")

        async def shot(name):
            r = await cmd("Page.captureScreenshot", format="png", captureBeyondViewport=True); open(f"{OUT}/{name}.png", "wb").write(base64.b64decode(r["data"]))

        async def wait_for(js, timeout=15):
            t0 = time.time()
            while time.time() - t0 < timeout:
                if await ev(js): return True
                await asyncio.sleep(0.25)
            return False

        async def setv(sel, v):
            await ev("(()=>{const e=document.querySelector(%s);e.value=%s;e.dispatchEvent(new Event('input',{bubbles:true}));e.dispatchEvent(new Event('change',{bubbles:true}));return 1})()" % (json.dumps(sel), json.dumps(str(v))))

        async def drag(sel, x0, y0, x1, y1):
            r = await ev("(()=>{const e=document.querySelector(%s);e.scrollIntoView({block:'center'});const b=e.getBoundingClientRect();return [b.left,b.top,b.width,b.height]})()" % json.dumps(sel))
            L, T, W, H = r
            px = lambda x: L + x / 640 * W
            py = lambda y: T + y / 360 * H
            await cmd("Input.dispatchMouseEvent", type="mousePressed", x=px(x0), y=py(y0), button="left", clickCount=1)
            for i in range(1, 6): await cmd("Input.dispatchMouseEvent", type="mouseMoved", x=px(x0 + (x1 - x0) * i / 5), y=py(y0 + (y1 - y0) * i / 5), button="left")
            await cmd("Input.dispatchMouseEvent", type="mouseReleased", x=px(x1), y=py(y1), button="left", clickCount=1)

        S = "document.querySelector('[data-role=face-search]')"
        VIEW = "document.getElementById('view-search')"
        await cmd("Page.enable"); await cmd("Runtime.enable")
        await cmd("Emulation.setDeviceMetricsOverride", width=1440, height=2600, deviceScaleFactor=1, mobile=False)

        async def open_faces():
            await cmd("Page.navigate", url=BASE + "?t=%d#search" % int(time.time() * 1000))
            await wait_for("!!document.querySelector('#view-search [aria-label=\"Search mode\"]')", 20)
            await ev("document.querySelector('[data-role=mode-face]').click(), 1")
            await wait_for("!!document.querySelector('[data-role=face-pick-frame]') && !document.querySelector('[data-role=face-pick-frame]').disabled", 20)

        async def pick_frame(session, kind_id):
            await ev("document.querySelector('[data-role=face-pick-frame]').click(), 1")
            await wait_for("!!document.querySelector('.vm-modal [data-role=session-filter]') && document.querySelector('.vm-modal [data-role=session-filter]').options.length>=3")
            await setv(".vm-modal [data-role=session-filter]", session)
            await wait_for("document.querySelectorAll('.vm-modal [data-frame-kind]').length>=1")
            await wait_for("document.querySelectorAll('.vm-modal [data-frame-kind] img').length>=1")
            await ev("(()=>{const c=[...document.querySelectorAll('.vm-modal [data-frame-kind]')].find(c=>/%s/.test(c.innerText));c.click();return 1})()" % kind_id)

        # ---- the mode exists next to Full frame / Object search, and the camera source is the default
        await cmd("Page.navigate", url=BASE + "?t=%d#search" % int(time.time() * 1000))
        check("Visual Search offers Full frame search, Object search and Face search (BrightSign display)", await wait_for("(()=>{const r=document.querySelector('#view-search [aria-label=\"Search mode\"]');return !!r&&[...r.querySelectorAll('button')].map(b=>b.textContent).join('|')==='Full frame search|Object search|Face search (BrightSign display)'})()", 20),
              await ev("(document.querySelector('#view-search [aria-label=\"Search mode\"]')||{innerText:''}).innerText"))
        check("the audience camera is the default source and has no face search panel", await ev("!document.querySelector('[data-role=face-search]')") and await ev("[...document.querySelectorAll('#view-search [aria-label=\"Search source\"] button')].find(b=>/Audience Camera/.test(b.textContent)).classList.contains('on')"))
        await ev("document.querySelector('[data-role=mode-face]').click(), 1")
        check("choosing Face search switches to the BrightSign Display source (face search never runs on the camera)",
              await wait_for(f"!!{S} && [...document.querySelectorAll('#view-search [aria-label=\"Search source\"] button')].find(b=>/BrightSign Display/.test(b.textContent)).classList.contains('on')"))
        txt = await ev(f"{S}.innerText")
        check("the note says: display frames only, not verified identities, not a probability, no names, camera never used",
              all(k in txt for k in ("BrightSign display frame", "not verified identities", "not a probability", "no name or person record", "audience camera is never used")), txt[:400])
        check("synthetic pipeline is announced", await wait_for(f"!!document.querySelector('[data-role=face-synthetic]') && /Synthetic test pipeline/.test(document.querySelector('[data-role=face-synthetic]').innerText)"))
        scope = await ev("document.querySelector('[data-role=face-scope]').innerText")
        check("index scope before indexing: nothing processed, nothing indexed, no model yet, retention shown", "Frames processed" in scope and "0 (0 with faces" in scope and "no model has indexed a face yet" in scope and "72 h" in scope and "24 h" in scope, scope)
        await shot("1_face_search_empty")

        # ---- bounded backfill from the UI: ONE named session at a time, never "everything"
        SESS = "[data-role=face-backfill-session]"
        check("the backfill action asks for a session and is disabled until a valid one is named (no index-everything button)",
              await wait_for(f"!!document.querySelector('{SESS}')") and await ev("document.querySelector('[data-role=face-backfill]').disabled") is True
              and "no action that indexes every session" in await ev("document.querySelector('[data-role=face-scope-note]').innerText"))
        await ev("window.__bf=[];const of=window.fetch;window.fetch=function(u,o){try{if(String(u).includes('/faces/backfill')&&!String(u).includes('cancel'))window.__bf.push(o&&o.body)}catch(e){};return of.apply(this,arguments)};1")
        for bad in ("s*", "a b", "sa;sb", "x" * 65, ""):
            await setv(SESS, bad); await ev("document.querySelector('[data-role=face-backfill]').click(), 1")
            check(f"an invalid session name ({bad[:12]!r}) leaves the backfill button disabled and sends nothing", await ev("document.querySelector('[data-role=face-backfill]').disabled") is True and await ev("window.__bf.length") == 0)
        for sid, nf in (("sa", 4), ("sb", 2)):
            await setv(SESS, sid)
            check(f"naming session {sid} enables the button", await ev("document.querySelector('[data-role=face-backfill]').disabled") is False)
            await ev("document.querySelector('[data-role=face-backfill]').click(), 1")
            check(f"backfill of session {sid} runs and finishes in the UI ({nf} frames)", await wait_for("(()=>{const e=document.querySelector('[data-role=face-backfill-state]');return !!e&&/Backfill done: %d\\/%d/.test(e.innerText)})()" % (nf, nf), 40), await ev("(document.querySelector('[data-role=face-backfill-state]')||{innerText:'-'}).innerText"))
        bodies = [json.loads(b) for b in await ev("window.__bf")]
        check("every backfill request the dashboard sent names exactly one session and a limit, and nothing else", bodies == [{"session_id": "sa", "limit": 50}, {"session_id": "sb", "limit": 50}], bodies)
        await wait_for("/6 \\(5 with faces/.test((document.querySelector('[data-role=face-processed]')||{innerText:''}).innerText)", 15)
        scope = await ev("document.querySelector('[data-role=face-scope]').innerText")
        check("scope after indexing: 6 frames processed (5 with faces), 7 faces indexed (all flagged as synthetic test faces)", "6 (5 with faces" in scope and "7 (7 synthetic test faces)" in scope, scope)
        excl = await ev("document.querySelector('[data-role=face-exclusions]').innerText")
        check("quality exclusions are itemised with readable reasons", "too small" in excl and "too blurred" in excl and "2 of 9 detected faces not indexed" in excl, excl)
        model = await ev("document.querySelector('[data-role=face-model]').innerText")
        check("the model line names detector, aligner, embedder, dimension and SYNTHETIC", "synthetic_marker_detector" in model and "similarity5_112" in model and "mock_face_embedder" in model and "128-d" in model and "SYNTHETIC" in model, model)
        await shot("2_face_indexed")

        # ---- picker reuse + detection boxes
        await pick_frame("sa", "history #1")
        check("the display frame picker (shared with Object search) lists the session's frames",
              await wait_for("!!document.querySelector('[data-role=face-stage]') && document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2", 20), await ev("(document.querySelector('[data-role=face-stage]')||{innerText:''}).innerText"))
        check("two usable face boxes are drawn on the frame, numbered, both selectable", await ev("[...document.querySelectorAll('[data-role=face-stage] button.vm-face-box')].every(b=>b.dataset.faceStatus==='usable'&&b.tagName==='BUTTON')"))
        summ = await ev("document.querySelector('[data-role=face-detect-summary]').innerText")
        check("the summary says 2 faces detected, 2 usable", "2 faces detected" in summ and "2 usable" in summ, summ)
        check("the first usable face is pre-selected and the search button is enabled", await wait_for("(()=>{const b=document.querySelector('[data-role=face-stage] button.vm-face-box.selected');return !!b&&b.dataset.faceIndex==='0'&&!document.querySelector('[data-role=face-run]').disabled})()"))
        facts = await ev("document.querySelector('[data-role=face-frame-facts]').innerText")
        check("the frame facts show session, advertisement and offset", "session sa" in facts and "ad ad-a" in facts and "into the play" in facts and "±252 ms" in facts, facts)
        await shot("3_face_boxes")

        # ---- search
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("results appear: labelled visually similar faces / candidates, never identities",
              await wait_for("!!document.querySelector('[data-role=face-results]') && document.querySelectorAll('[data-role=face-hit]').length>=1", 20) and "not verified identities" in await ev("document.querySelector('[data-role=face-label]').innerText"))
        hits = await ev("document.querySelectorAll('[data-role=face-hit]').length")
        check("5 candidate faces are listed (7 indexed, minus the query frame's own two faces, which are excluded by default)", hits == 5, hits)
        card = await ev("document.querySelector('[data-role=face-hit]').innerText.replace(/\\n+/g,' | ')")
        check("a result card shows similarity, timestamp, frame, session, advertisement, offset, uncertainty, quality and the Proof-of-Play link",
              "similarity " in card and "session s" in card and "ad ad-" in card and "into the play" in card and "±" in card and "px" in card and "Open Proof-of-Play session" in card and "synthetic" in card, card)
        sims = await ev("[...document.querySelectorAll('[data-role=face-sim]')].map(e=>parseFloat(e.innerText.replace('similarity ','')))")
        check("results are ordered by similarity", sims == sorted(sims, reverse=True) and len(sims) == 5, sims)
        check("crop thumbnails load", await wait_for("(()=>{const i=[...document.querySelectorAll('[data-role=face-hit] img')];return i.length>=5&&i.every(x=>x.complete&&x.naturalWidth>20)})()"))
        qs = await ev("document.querySelector('[data-role=face-query-summary]').innerText")
        check("the query summary says how many indexed faces were compared and that the query frame's own faces are excluded", "5 indexed faces compared (of 7)" in qs and "excluded" in qs, qs)
        await shot("4_face_results")

        # include the query frame's own faces
        await ev("document.querySelector('[data-role=face-exclude-query]').click(), 1")
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("with 'exclude the query frame' off, the query's own indexed face is returned with similarity ~1 (a reminder of why it is excluded by default)",
              await wait_for("(()=>{const s=[...document.querySelectorAll('[data-role=face-sim]')].map(e=>parseFloat(e.innerText.replace('similarity ','')));return s.length>=6&&s[0]>0.999})()", 20))
        await ev("document.querySelector('[data-role=face-exclude-query]').click(), 1")

        # ---- compare dialog + session link
        await ev("document.querySelector('[data-role=face-hit]').click(), 1")
        check("the compare dialog shows query vs result crops, the original frame with the face box, details and the session link",
              await wait_for("(()=>{const m=document.querySelector('.vm-modal [data-role=face-compare]');return !!m&&/not a verified identity/i.test(m.innerText)&&!!m.querySelector('.vm-roi-box')&&!!m.querySelector('[data-role=session-link]')&&/similarity [01]\\./.test(m.innerText)})()"), await ev("(document.querySelector('.vm-modal')||{innerText:''}).innerText.slice(0,500)"))
        check("the original display frame loads in the dialog", await wait_for("(()=>{const i=document.querySelector('.vm-modal .vm-roi-frame img');return !!i&&i.complete&&i.naturalWidth===640})()"))
        await shot("5_face_compare")
        href = await ev("document.querySelector('.vm-modal [data-role=session-link]').getAttribute('href')")
        await ev("document.querySelector('.vm-modal [data-role=session-link]').click(), 1")
        check("the session link opens the Proof-of-Play session", href in ("#pop?session=sa", "#pop?session=sb") and await wait_for("location.hash.startsWith('#pop')", 15), (href, await ev("location.hash")))

        # ---- excluded faces and explicit rejections
        await open_faces()
        await pick_frame("sa", "history #4")
        ok3 = await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===3 && document.querySelectorAll('[data-role=face-stage] button.vm-face-box.rejected').length===2", 20)
        check("a frame with a good, a too-small and a blurred face: 3 boxes, 1 usable, 2 excluded with reasons", ok3, await ev("(document.querySelector('[data-role=face-search]')||{innerText:''}).innerText.slice(0,600)"))
        summ = (await ev("(document.querySelector('[data-role=face-detect-summary]')||{innerText:''}).innerText")) or ""
        check("the summary itemises the exclusions", "3 faces detected" in summ and "1 usable" in summ and "2 excluded" in summ and "too small" in summ and "too blurred" in summ, summ)
        lst = (await ev("(document.querySelector('[data-role=face-list]')||{innerText:''}).innerText")) or ""
        check("the face list explains each excluded face", "excluded: the face is too small" in lst and "excluded: the face is too blurred" in lst, lst)
        await ev("document.querySelector('[data-role=face-stage] button.vm-face-box.rejected').click(), 1")
        check("selecting an excluded face disables the search and says why", await wait_for("document.querySelector('[data-role=face-run]').disabled && !!document.querySelector('[data-role=face-selection-excluded]')") and "cannot be searched" in await ev("document.querySelector('[data-role=face-selection-excluded]').innerText"))
        await shot("6_face_excluded")
        # draw an ROI over empty background: the server rejects it explicitly
        await drag("[data-role=face-stage]", 470, 250, 560, 330)
        check("drawing a box over empty background enables the search (the server decides whether a face is inside)", await wait_for("!document.querySelector('[data-role=face-run]').disabled && document.querySelector('[data-role=roi-w]').value!==''", 10), await ev("document.querySelector('[data-role=roi-w]').value"))
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("... and the answer is an explicit rejection, not a misleading match",
              await wait_for("!!document.querySelector('[data-role=face-rejected]')", 15) and "No search was run" in await ev("document.querySelector('[data-role=face-rejected]').innerText") and "no detectable face" in await ev("document.querySelector('[data-role=face-rejected]').innerText"), await ev("(document.querySelector('[data-role=face-results]')||{innerText:''}).innerText"))
        check("no result cards are shown for a rejected query", await ev("document.querySelectorAll('[data-role=face-hit]').length") == 0)
        await shot("7_face_rejected")
        # type the box of the tiny face: rejected as too small
        for k, v in (("x", 255), ("y", 55), ("w", 45), ("h", 45)): await setv(f"[data-role=roi-{k}]", v)
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("a box around the too-small face is rejected with that reason", await wait_for("!!document.querySelector('[data-role=face-rejected]') && /too small/.test(document.querySelector('[data-role=face-rejected]').innerText)", 15), await ev("(document.querySelector('[data-role=face-results]')||{innerText:''}).innerText"))
        # a loose box around the good face is accepted
        for k, v in (("x", 84), ("y", 34), ("w", 112), ("h", 112)): await setv(f"[data-role=roi-{k}]", v)
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("a loosely drawn box around the good face is accepted and searched", await wait_for("document.querySelectorAll('[data-role=face-hit]').length>=1", 15), await ev("(document.querySelector('[data-role=face-results]')||{innerText:''}).innerText.slice(0,300)"))

        # ---- search with a result, filters
        await ev("document.querySelector('[data-role=face-search-from-hit]').click(), 1")
        check("'Search with this face' searches by the indexed face", await wait_for("/indexed face #\\d+/.test((document.querySelector('[data-role=face-query-summary]')||{innerText:''}).innerText)", 15), await ev("(document.querySelector('[data-role=face-query-summary]')||{innerText:''}).innerText"))
        await setv("[data-role=face-session-filter]", "sb")
        await ev("document.querySelector('[data-role=face-pick-frame]').scrollIntoView(), 1")
        await pick_frame("sa", "history #1")
        await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2", 20)
        await ev("document.querySelector('[data-role=face-run]').click(), 1")
        check("the session filter limits the results to that session", await wait_for("(()=>{const c=[...document.querySelectorAll('[data-role=face-hit]')];return c.length>=1&&c.every(x=>/session sb/.test(x.innerText))})()", 15), await ev("[...document.querySelectorAll('[data-role=face-hit]')].map(x=>x.innerText.slice(0,80)).join(' // ')"))
        await setv("[data-role=face-session-filter]", "")

        # ---- the camera is untouched
        await ev("[...document.querySelectorAll('#view-search [aria-label=\"Search source\"] button')].find(b=>/Audience Camera/.test(b.textContent)).click(), 1")
        check("switching to the Audience Camera hides face search and shows the unchanged camera full-frame search", await wait_for("!document.querySelector('[data-role=face-search]') || document.querySelector('[data-role=face-search]').offsetParent===null") and await ev("!!document.querySelector('#view-search fieldset')") and await ev("document.querySelector('[data-role=mode-face]').classList.contains('on')===false"))

        # ---- a frame whose JPEG is gone
        removed = 0
        for dp, _, fn in os.walk(os.path.join(POP, "pop", "history")):
            for f in fn:
                if f.endswith("_0.jpg") or f.endswith(".jpg"): os.remove(os.path.join(dp, f)); removed += 1
        check("display history JPEGs removed (simulated loss, synthetic data only)", removed >= 6, removed)
        await open_faces()
        await ev("document.querySelector('[data-role=face-pick-frame]').click(), 1")
        await wait_for("document.querySelectorAll('.vm-modal [data-frame-kind]').length>=1")
        await ev("document.querySelector('.vm-modal [data-frame-kind]:not([disabled])') ? document.querySelector('.vm-modal [data-frame-kind]:not([disabled])').click() : document.querySelector('.vm-modal .vm-modal-head button').click(), 1")
        check("a frame whose JPEG is gone gives an honest message instead of boxes", await wait_for("/JPEG is missing|removed by retention/.test((document.querySelector('[data-role=face-search]')||{innerText:''}).innerText)", 15), await ev("(document.querySelector('[data-role=face-search]')||{innerText:''}).innerText.slice(0,500)"))
        await shot("8_face_frame_gone")
        check("no console errors in the enabled flow", not [l for l in logs if "favicon" not in l and "404" not in l and "410" not in l and "Failed to load resource" not in l], logs)

        # ---- disabled by default
        stop(api); procs.remove(api); write_cfg(cfg, faces=False)
        api2 = start([API_BIN, "--config", cfg, "--port", str(API_PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--status-file", os.path.join(tmp, "st.json")], "api2.log"); time.sleep(2.5)
        await open_faces()
        check("face search disabled in the configuration: the panel says so, offers no search and no indexing",
              await wait_for("!!document.querySelector('[data-role=face-disabled]')", 20) and await ev("document.querySelector('[data-role=face-pick-frame]').disabled") and await ev("!document.querySelector('[data-role=face-backfill]')"),
              await ev("(document.querySelector('[data-role=face-search]')||{innerText:''}).innerText.slice(0,300)"))
        await shot("9_face_disabled")
        # ---- enabled but the real models are not packaged
        stop(api2); procs.remove(api2); write_cfg(cfg, faces=True, backend="rknn")
        start([API_BIN, "--config", cfg, "--port", str(API_PORT), "--provider", "mock:64", "--detector", "mock", "--no-reexec", "--status-file", os.path.join(tmp, "st.json")], "api3.log"); time.sleep(2.5)
        await open_faces()
        check("enabled with real models that are not packaged: an honest 'models are not available' banner, no fake results",
              await wait_for("!!document.querySelector('[data-role=face-models-unavailable]')", 20) and "not available" in await ev("document.querySelector('[data-role=face-models-unavailable]').innerText") and await ev("!document.querySelector('[data-role=face-backfill]')"),
              await ev("(document.querySelector('[data-role=face-search]')||{innerText:''}).innerText.slice(0,400)"))
        await shot("10_face_models_unavailable")
    for p in procs[::-1]: stop(p)
    print("RESULT %d/%d passed" % (sum(results), len(results)))
    shutil.rmtree(tmp, ignore_errors=True)
    sys.exit(0 if all(results) else 1)

try:
    asyncio.run(main())
except Exception:
    import traceback; traceback.print_exc()
    for p in procs[::-1]: stop(p)
    sys.exit(2)
