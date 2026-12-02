#!/usr/bin/env python3
"""Real-browser (Chrome CDP) test of Visual Search -> Face search against the REAL XT5 dashboard (read/search only, nothing is changed on the player).

  faces_xt5_live_cdp.py PLAYER_BASE OUTDIR [--session-a SID] [--session-b SID] [--ad-a MEDIA] [--ad-b MEDIA] [--non-synth SID]        e.g. http://192.168.0.165:20300/  /tmp/out

Prerequisite: the server runs the MOCK face backend and has indexed one synthetic ad-A session and one synthetic ad-B session (default names synth-a2-1 / synth-b2-1, ads synth-ad-a2 / synth-ad-b2, see
docs/FACE_XT5_LIVE_SCAN_REPORT.md); the names are parameters, so a player that has since played other sessions, or the host harness tests/browser/faces_live_ui_host.py (which creates exactly such
sessions deterministically), can run the same 28 checks. --non-synth names a session outside the indexing scope; without it one is looked up in the latest display frames, and when the player has none
(or the picker no longer lists it) that one check is reported SKIP, never silently passed.
Person 1 = blue/yellow stripes (ads A and B), Person 2 = green/red checker (ad B only), Person 3 = cyan/black rings (ad A only). Every score is a MOCK artefact.
Drives only the existing UI: frame picker, face boxes, search, draw-a-box, compare dialog, session link, filters. Chrome runs on the host, headless.
"""
import asyncio, base64, json, os, signal, subprocess, sys, time, urllib.request, websockets

BASE, OUT = sys.argv[1], sys.argv[2]
_opt = {"--session-a": "synth-a2-1", "--session-b": "synth-b2-1", "--ad-a": "synth-ad-a2", "--ad-b": "synth-ad-b2", "--non-synth": ""}
for _i, _a in enumerate(sys.argv[3:], 3):
    if _a in _opt: _opt[_a] = sys.argv[_i + 1]
SA, SB, AD_A, AD_B, NONSYN = _opt["--session-a"], _opt["--session-b"], _opt["--ad-a"], _opt["--ad-b"], _opt["--non-synth"]
os.makedirs(OUT, exist_ok=True)
CDP_PORT = 9631
results, logs, procs, facts, skipped = [], [], [], {}, []


def check(name, cond, extra=""):
    results.append(bool(cond)); print(("PASS " if cond else "FAIL ") + name + ((" -- " + str(extra)[:600]) if not cond and extra != "" else ""), flush=True)


def skip(name, why):
    skipped.append(name); print("SKIP " + name + " -- " + why, flush=True)


def api(path, body=None):
    req = urllib.request.Request(BASE.rstrip("/") + path, data=json.dumps(body).encode() if body is not None else None, method="POST" if body is not None else "GET",
                                 headers={"Content-Type": "application/json", "Origin": BASE.rstrip("/")})
    return json.loads(urllib.request.urlopen(req, timeout=60).read())


async def main():
    p = subprocess.Popen(["/usr/bin/google-chrome", "--headless=new", "--no-sandbox", "--disable-gpu", f"--remote-debugging-port={CDP_PORT}", f"--user-data-dir={OUT}/profile",
                          "--window-size=1440,2600", "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); procs.append(p)
    time.sleep(3)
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

        async def cmd(method, **pr):
            nonlocal n; n += 1; f = asyncio.get_event_loop().create_future(); pend[n] = f
            await ws.send(json.dumps({"id": n, "method": method, "params": pr})); r = await f; return r.get("result", r)

        async def ev(js):
            r = await cmd("Runtime.evaluate", expression=js, awaitPromise=True, returnByValue=True)
            if "exceptionDetails" in r: logs.append("EVALERR " + json.dumps(r["exceptionDetails"])[:200] + " :: " + js[:160])
            return r.get("result", {}).get("value")

        async def shot(name):
            r = await cmd("Page.captureScreenshot", format="png", captureBeyondViewport=True); open(f"{OUT}/{name}.png", "wb").write(base64.b64decode(r["data"]))

        async def wait_for(js, timeout=20):
            t0 = time.time()
            while time.time() - t0 < timeout:
                if await ev(js): return True
                await asyncio.sleep(0.25)
            return False

        async def setv(sel, v):
            await ev("(()=>{const e=document.querySelector(%s);e.value=%s;e.dispatchEvent(new Event('input',{bubbles:true}));e.dispatchEvent(new Event('change',{bubbles:true}));return 1})()" % (json.dumps(sel), json.dumps(str(v))))

        async def drag(sel, x0, y0, x1, y1):
            L, T, W, H = await ev("(()=>{const e=document.querySelector(%s);e.scrollIntoView({block:'center'});const b=e.getBoundingClientRect();return [b.left,b.top,b.width,b.height]})()" % json.dumps(sel))
            px = lambda x: L + x / 640 * W
            py = lambda y: T + y / 360 * H
            await cmd("Input.dispatchMouseEvent", type="mousePressed", x=px(x0), y=py(y0), button="left", clickCount=1)
            for i in range(1, 6): await cmd("Input.dispatchMouseEvent", type="mouseMoved", x=px(x0 + (x1 - x0) * i / 5), y=py(y0 + (y1 - y0) * i / 5), button="left")
            await cmd("Input.dispatchMouseEvent", type="mouseReleased", x=px(x1), y=py(y1), button="left", clickCount=1)

        S = "document.querySelector('[data-role=face-search]')"
        await cmd("Page.enable"); await cmd("Runtime.enable")
        await cmd("Emulation.setDeviceMetricsOverride", width=1440, height=2600, deviceScaleFactor=1, mobile=False)

        async def open_faces():
            await cmd("Page.navigate", url=BASE + "?t=%d#search" % int(time.time() * 1000))
            await wait_for("!!document.querySelector('#view-search [aria-label=\"Search mode\"]')", 30)
            await ev("document.querySelector('[data-role=mode-face]').click(), 1")
            await wait_for("!!document.querySelector('[data-role=face-pick-frame]') && !document.querySelector('[data-role=face-pick-frame]').disabled", 30)

        async def pick_frame(session, frame_id):
            await ev("document.querySelector('[data-role=face-pick-frame]').click(), 1")
            await wait_for("!!document.querySelector('.vm-modal [data-role=session-filter]') && document.querySelector('.vm-modal [data-role=session-filter]').options.length>=3")
            await setv(".vm-modal [data-role=session-filter]", session)
            await wait_for("document.querySelectorAll('.vm-modal [data-frame-kind] img').length>=1", 30)
            ok = await ev("(()=>{const c=[...document.querySelectorAll('.vm-modal [data-frame-kind]')].find(c=>c.innerText.includes('#%s'));if(!c)return false;c.click();return true})()" % frame_id)
            return ok

        async def run_search():
            await ev("document.querySelectorAll('[data-role=face-hit]').forEach(e=>e.remove()), 1")      # stale cards of the previous query must not satisfy the wait
            t0 = time.time()
            await ev("document.querySelector('[data-role=face-run]').click(), 1")
            ok = await wait_for("document.querySelectorAll('[data-role=face-hit]').length>=1", 30)
            return ok, (time.time() - t0) * 1000

        async def hits():
            return await ev("[...document.querySelectorAll('[data-role=face-hit]')].map(c=>({t:c.innerText.replace(/\\n+/g,' | ')}))") or []

        def parse(h):
            t = h["t"]; sim = float(t.split("similarity ")[1].split()[0]); sess = [w for w in t.replace("|", " ").split() if w.startswith("synth-")]
            return sim, (sess[0] if sess else "?")

        def hit_ads(hs):
            # the card text carries the dashboard's adText(): "ad <expected_media_id>", so the ad is read from the field, not guessed from the session name
            import re
            return [(re.search(r"\bad (\S+)", x["t"]) or [None, "?"])[1] for x in hs]

        # ---- discover what the player holds (read-only API, used to choose frames)
        allf = []; off = 0
        while True:
            fs = api(f"/api/vm/faces?limit=100&offset={off}")["faces"]; allf += fs
            if len(fs) < 100: break
            off += 100
        a2 = [f for f in allf if f["session_id"] == SA]; b2 = [f for f in allf if f["session_id"] == SB]
        fa = {}; fb = {}
        for f in a2: fa.setdefault(f["frame_id"], []).append(f)
        for f in b2: fb.setdefault(f["frame_id"], []).append(f)
        frame_a = sorted([fid for fid, v in fa.items() if len(v) == 2])[len([1 for fid, v in fa.items() if len(v) == 2]) // 2]          # a mid-play ad-A frame with both markers usable
        frame_b = next((fid for fid, v in sorted(fb.items()) if len(v) == 2), None)                                                   # an ad-B frame in which Person 2 AND Person 1 are both usable
        facts.update(frame_a=frame_a, frame_b=frame_b, faces_total=len(allf))
        check("the player holds faces indexed from synthetic sessions only", all(f["session_id"].startswith("synth-") for f in allf) and len(allf) > 0, {f["session_id"] for f in allf})
        check("a frame of ad B in which both Person 2 and Person 1 were usable exists", frame_b is not None)

        # ---- empty state + labelling
        await open_faces()
        txt = await ev(f"{S}.innerText")
        check("the note says: display frames only, not verified identities, not a probability, camera never used", all(k in txt for k in ("BrightSign display frame", "not verified identities", "not a probability", "audience camera is never used")), txt[:300])
        check("the synthetic (mock) pipeline is announced", await wait_for("!!document.querySelector('[data-role=face-synthetic]') && /Synthetic test pipeline/.test(document.querySelector('[data-role=face-synthetic]').innerText)"))
        scope = await ev("document.querySelector('[data-role=face-scope]').innerText"); facts["scope_text"] = scope
        check("the index scope shows processed frames, indexed faces and synthetic test faces", "Frames processed" in scope and "synthetic test faces" in scope, scope)
        model = await ev("document.querySelector('[data-role=face-model]').innerText"); facts["model_text"] = model
        check("the model line names the synthetic detector and mock embedder and says SYNTHETIC", "synthetic_marker_detector" in model and "mock_face_embedder" in model and "SYNTHETIC" in model, model)
        await shot("xt5_1_face_search_index_scope")

        # ---- frame picker + boxes (ad A)
        check("the display-frame picker lists the session's frames and selects an ad-A frame", await pick_frame(SA, frame_a))
        check("two usable face boxes are drawn on the ad-A frame", await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2 && [...document.querySelectorAll('[data-role=face-stage] button.vm-face-box')].every(b=>b.dataset.faceStatus==='usable')", 30))
        facts_txt = await ev("document.querySelector('[data-role=face-frame-facts]').innerText"); facts["frame_facts"] = facts_txt
        check("the frame facts show session, advertisement and offset", SA in facts_txt and AD_A in facts_txt and "into the play" in facts_txt, facts_txt)
        await shot("xt5_2_frame_boxes_ad_a")

        # ---- Person 1 (left box): search across ALL stored frames, then restricted to ad B
        await ev("document.querySelector('[data-role=face-stage] button.vm-face-box[data-face-index=\"0\"]').click(), 1")
        ok, ms = await run_search(); facts["ui_search_ms_person1_all"] = round(ms)
        check("Person 1 query returns results labelled as candidates, not identities", ok and "not verified identities" in (await ev("document.querySelector('[data-role=face-label]').innerText")))
        h = [parse(x) for x in await hits()]
        check("Person 1 results are ordered by similarity and the top candidates are near-identical (the same marker in other frames)", [s for s, _ in h] == sorted([s for s, _ in h], reverse=True) and h[0][0] > 0.99, h[:6])
        check("crop thumbnails load", await wait_for("(()=>{const i=[...document.querySelectorAll('[data-role=face-hit] img')];return i.length>=1&&i.every(x=>x.complete&&x.naturalWidth>20)})()"))
        await shot("xt5_3_person1_results_all")
        await setv("[data-role=face-session-filter]", SB)
        ok, ms = await run_search(); facts["ui_search_ms_person1_adB"] = round(ms)
        h = [(parse(x), x["t"]) for x in await hits()]; sims = [s for (s, _), _ in h]
        check("restricted to ad B: every result comes from the ad-B session", ok and all(sess == SB for (_, sess), _ in h), h[:3])
        n_p1 = len([f for f in b2 if f["box"]["x"] >= 200])                  # right-hand marker of ad B = Person 1 (ground truth of the synthetic ad)
        check("the first page of results (top 8) is all Person 1 in ad B (similarity >= 0.8)", len(sims) >= 1 and all(s >= 0.8 for s in sims), sims)
        qf = sorted([f for f in a2 if f["box"]["x"] < 200], key=lambda f: f["face_id"])[len([f for f in a2 if f["box"]["x"] < 200]) // 2]
        full = api("/api/vm/faces/search", {"face_id": qf["face_id"], "top_k": 50, "session_id": SB})["hits"]
        fs = [(hh["similarity"], next(f for f in allf if f["face_id"] == hh["face_id"])["box"]["x"] >= 200) for hh in full]      # (similarity, is_person1)
        first = fs[:n_p1]; rest = fs[n_p1:]
        facts["person1_vs_adB"] = {"person1_faces_in_adB": n_p1, "p1_min": round(min(s for s, _ in first), 3), "p1_max": round(max(s for s, _ in first)), "other_max": round(max((s for s, _ in rest), default=0), 3), "other_n": len(rest)}
        check("full ranking (API, top 50): all %d Person-1 faces of ad B rank before every Person-2 face, with a clear gap (mock scores, not accuracy)" % n_p1,
              all(is1 for _, is1 in first) and not any(is1 for _, is1 in rest) and (not rest or max(s for s, _ in rest) < min(s for s, _ in first) - 0.1), facts["person1_vs_adB"])
        await shot("xt5_4_person1_results_ad_b")
        card = h[0][1]
        check("a result card shows similarity, timestamp, session, advertisement, offset, quality and the Proof-of-Play link", all(k in card for k in ("similarity ", "session " + SB, AD_B, "into the play", "px", "Open Proof-of-Play session")), card)

        # ---- compare dialog + session link
        await ev("document.querySelector('[data-role=face-hit]').click(), 1")
        check("the compare dialog shows query vs result, the original frame with the box, details and the session link",
              await wait_for("(()=>{const m=document.querySelector('.vm-modal [data-role=face-compare]');return !!m&&/not a verified identity/i.test(m.innerText)&&!!m.querySelector('.vm-roi-box')&&!!m.querySelector('[data-role=session-link]')&&/similarity [01]\\./.test(m.innerText)})()"))
        check("the original display frame loads in the dialog", await wait_for("(()=>{const i=document.querySelector('.vm-modal .vm-roi-frame img');return !!i&&i.complete&&i.naturalWidth===640})()"))
        await shot("xt5_5_compare_view")
        href = await ev("document.querySelector('.vm-modal [data-role=session-link]').getAttribute('href')")
        await ev("document.querySelector('.vm-modal [data-role=session-link]').click(), 1")
        check("the session link opens the Proof-of-Play session of the result", href == "#pop?session=" + SB and await wait_for("location.hash.startsWith('#pop')", 15), (href, await ev("location.hash")))
        await shot("xt5_6_pop_session_link")

        # ---- Person 3 (right box of the ad-A frame): ad-A-only marker
        await open_faces(); await pick_frame(SA, frame_a)
        await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2", 30)
        await ev("document.querySelector('[data-role=face-stage] button.vm-face-box[data-face-index=\"1\"]').click(), 1")
        ok, ms = await run_search(); facts["ui_search_ms_person3"] = round(ms)
        h = [parse(x) for x in await hits()]
        check("Person 3 (an ad-A-only marker) is matched to its own marker in other ad-A frames first", ok and len(h) >= 1 and all(sim > 0.99 for sim, _ in h[:3]) and h[0][1] != SB and h[0][1].startswith("synth-"), h[:5])      # ties at 1.0 between sessions that show the same marker are expected: any other synthetic ad-A session may come first
        await setv("[data-role=face-session-filter]", SB); ok, _ = await run_search()
        hb = [parse(x) for x in await hits()]; facts["person3_vs_adB"] = [s for s, _ in hb[:6]]
        check("against ad B alone, Person 3 has no close match (no result above 0.7; mock scores)", ok and max(s for s, _ in hb) < 0.7, hb[:6])
        await shot("xt5_7_person3_no_match_in_ad_b")

        # ---- draw-a-box (Person 1 in an ad-A frame)
        await open_faces(); await pick_frame(SA, frame_a)
        await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2", 30)
        box = sorted([f for f in fa[frame_a]], key=lambda f: f["box"]["x"])[0]["box"]
        await drag("[data-role=face-stage]", box["x"] - 6, box["y"] - 6, box["x"] + box["w"] + 6, box["y"] + box["h"] + 6)
        check("drawing a box fills the region fields and enables the search", await wait_for("!document.querySelector('[data-role=face-run]').disabled && document.querySelector('[data-role=roi-w]').value!==''", 10))
        ok, ms = await run_search(); facts["ui_search_ms_drawn_box"] = round(ms)
        h = [parse(x) for x in await hits()]
        check("the drawn-box search returns near-identical Person 1 candidates", ok and h[0][0] > 0.95, h[:4])
        await shot("xt5_8_draw_a_box_search")

        # ---- Person 2 (ad B): query by a Person-2 frame, expect ad-B Person-2 frames first
        if frame_b:
            await open_faces(); check("an ad-B frame containing Person 2 and Person 1 is selectable", await pick_frame(SB, frame_b))
            await wait_for("document.querySelectorAll('[data-role=face-stage] button.vm-face-box').length===2", 30)
            await ev("document.querySelector('[data-role=face-stage] button.vm-face-box[data-face-index=\"0\"]').click(), 1")      # left = Person 2 in ad B
            ok, ms = await run_search(); facts["ui_search_ms_person2"] = round(ms)
            hs = await hits(); h = [parse(x) for x in hs]; ads = hit_ads(hs)
            check("Person 2 is matched to Person 2 in ad-B frames (expected_media_id == ad B) first (different person from Person 1)", ok and h[0][0] > 0.99 and all(a == AD_B for a in ads[:5]), list(zip(h[:5], ads[:5])))
            await shot("xt5_9_person2_results")

        # ---- a frame of a NON-synthetic session: refused by the indexing scope (fail closed), no search offered
        await open_faces()
        ns = NONSYN
        if not ns:                                                                                                  # no name given: the newest frame of any non-synthetic session the player still lists
            for fr in api("/api/vm/display-frames?limit=500")["frames"]:
                if not fr["session_id"].startswith("synth-"): ns = fr["session_id"]; break
        nf = api("/api/vm/display-frames?session_id=%s&limit=1" % ns)["frames"] if ns else []
        listed = False
        if nf:
            await ev("document.querySelector('[data-role=face-pick-frame]').click(), 1")
            await wait_for("!!document.querySelector('.vm-modal [data-role=session-filter]') && document.querySelector('.vm-modal [data-role=session-filter]').options.length>=2")
            listed = bool(await ev("[...document.querySelector('.vm-modal [data-role=session-filter]').options].some(o=>o.value===%s)" % json.dumps(ns)))
            await ev("document.querySelector('.vm-modal [data-action=close], .vm-modal .vm-modal-close, .vm-modal button[aria-label=Close]')?.click(), 1")
            await open_faces()
        if nf and listed:
            check("a frame of a non-synthetic session can be opened in the picker", await pick_frame(ns, nf[0]["id"]))
            txt = lambda: ev("document.querySelector('[data-role=face-search]').innerText")
            check("the page says that session is outside the indexing scope and offers no search (nothing detected, nothing stored)",
                  await wait_for("/outside the (indexing|configured)[^.]*scope/i.test(document.querySelector('[data-role=face-search]').innerText)", 30) and await ev("document.querySelector('[data-role=face-run]').disabled"), (await txt())[-300:])
            await shot("xt5_10_out_of_scope_frame")
        else:
            why = "no non-synthetic session found" if not nf else "the session is no longer in the picker's list (it shows the most recent sessions only)"
            skip("a frame of a non-synthetic session can be opened in the picker", why); skip("the page says that session is outside the indexing scope and offers no search", why)
        check("no console errors or exceptions in the page", not logs, logs[-4:])
    for pr in procs:
        try: pr.send_signal(signal.SIGTERM); pr.wait(timeout=5)
        except Exception: pr.kill()
    json.dump(facts, open(f"{OUT}/facts.json", "w"), indent=1)
    print(f"RESULT {sum(results)}/{len(results)} passed" + (f", {len(skipped)} SKIPPED (not passed, not failed): {skipped}" if skipped else ""))
    sys.exit(0 if all(results) else 1)

asyncio.run(main())
