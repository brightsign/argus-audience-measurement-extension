#!/usr/bin/env python3
"""Real-browser (Chrome CDP) test of the SCOPED manual indexing action of Face search, against the REAL XT5 dashboard.

  faces_xt5_scope_ui_cdp.py PLAYER_BASE OUTDIR SYNTH_SESSION PRODUCTION_SESSION [OTHER_NON_SYNTH_SESSION ...]

Prerequisite: mock face backend, live scan restricted to ["synth-"], SYNTH_SESSION a played synthetic session that is NOT yet indexed (so the manual backfill visibly adds observations).
Checks: the action needs an exact session id, stays disabled for invalid ids and for every session outside the configured scope (production, other test sessions,
look-alikes) and sends nothing for them (button click AND Enter in the field); a synth- session is indexed from the UI; every backfill request the page sent is exactly
{"session_id": <the synthetic session>, "limit": 50}.  Chrome runs on the host; the only write on the player is the allowed scoped synthetic backfill.
"""
import asyncio, base64, json, os, signal, subprocess, sys, time, urllib.request, websockets

BASE, OUT, SYN, PROD = sys.argv[1].rstrip("/") + "/", sys.argv[2], sys.argv[3], sys.argv[4]
OTHERS = sys.argv[5:]
os.makedirs(OUT, exist_ok=True)
CDP_PORT = 9632
results, logs, procs, facts = [], [], [], {}


def check(name, cond, extra=""):
    results.append(bool(cond)); print(("PASS " if cond else "FAIL ") + name + ((" -- " + str(extra)[:600]) if not cond and extra != "" else ""), flush=True)


def api(path, body=None):
    req = urllib.request.Request(BASE.rstrip("/") + path, data=json.dumps(body).encode() if body is not None else None, method="POST" if body is not None else "GET",
                                 headers={"Content-Type": "application/json", "Origin": BASE.rstrip("/")})
    return json.loads(urllib.request.urlopen(req, timeout=60).read())


async def main():
    p = subprocess.Popen(["/usr/bin/google-chrome", "--headless=new", "--no-sandbox", "--disable-gpu", f"--remote-debugging-port={CDP_PORT}", f"--user-data-dir={OUT}/profile",
                          "--window-size=1440,2200", "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); procs.append(p)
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

        SESS, BTN = "[data-role=face-backfill-session]", "[data-role=face-backfill]"
        await cmd("Page.enable"); await cmd("Runtime.enable")
        await cmd("Emulation.setDeviceMetricsOverride", width=1440, height=2200, deviceScaleFactor=1, mobile=False)
        await cmd("Page.navigate", url=BASE + "?t=%d#search" % int(time.time() * 1000))
        await wait_for("!!document.querySelector('#view-search [aria-label=\"Search mode\"]')", 30)
        await ev("document.querySelector('[data-role=mode-face]').click(), 1")
        check("Face search opens on the player and shows the session field and the indexing action", await wait_for(f"!!document.querySelector('{SESS}') && !!document.querySelector('{BTN}')", 30))
        note = await ev("document.querySelector('[data-role=face-scope-note]').innerText")
        check("the scope note names the configured prefix 'synth-' and says live scan, backfill, detection and search by box follow it", "synth-" in note and "only sessions whose id starts with" in note and "backfill" in note, note)
        check("there is no 'Index the 50 most recent frames' action (the unscoped button is gone)", "most recent" not in (await ev("document.querySelector('[data-role=face-search]').innerText")), "")
        check("the action is disabled until a session id is typed", await ev(f"document.querySelector('{BTN}').disabled") is True)
        await ev("window.__bf=[];const of=window.fetch;window.fetch=function(u,o){try{if(String(u).includes('/faces/backfill')&&!String(u).includes('cancel'))window.__bf.push(o&&o.body)}catch(e){};return of.apply(this,arguments)};1")

        async def sent(): return await ev("window.__bf.length")

        async def enter(sel):
            await ev("(()=>{const e=document.querySelector(%s);e.focus();for(const t of ['keydown','keypress','keyup'])e.dispatchEvent(new KeyboardEvent(t,{key:'Enter',code:'Enter',keyCode:13,which:13,bubbles:true}));return 1})()" % json.dumps(sel))

        for label, bad in [("a wildcard", "s*"), ("a space", "a b"), ("two ids", f"{SYN};{PROD}"), ("65 characters", "x" * 65), ("empty", ""), ("a separator list", f"{SYN},{PROD}")]:
            await setv(SESS, bad); await ev(f"document.querySelector('{BTN}').click(), 1"); await enter(SESS)
            check(f"an invalid id ({label}) leaves the action disabled and sends nothing", await ev(f"document.querySelector('{BTN}').disabled") is True and await sent() == 0)
        outside = [("the production session", PROD), ("a look-alike 'synthetic-1'", "synthetic-1"), ("upper case 'SYNTH-1'", "SYNTH-1"), ("'x-synth-1'", "x-synth-1")] + [(f"the test session {o}", o) for o in OTHERS]
        for label, sid in outside:
            await setv(SESS, sid); await ev(f"document.querySelector('{BTN}').click(), 1"); await enter(SESS)
            dis = await ev(f"document.querySelector('{BTN}').disabled")
            check(f"{label} ({sid}) is outside the scope: the action stays disabled and the page sends nothing (click and Enter)", dis is True and await sent() == 0)
        await shot("scope_ui_1_production_session_blocked")

        before = api("/api/vm/faces?limit=1&session_id=" + SYN)["total"]; st0 = api("/api/vm/faces/status")["indexer"]
        await setv(SESS, SYN)
        check(f"typing the synthetic session {SYN} enables the action", await ev(f"document.querySelector('{BTN}').disabled") is False)
        bf0 = st0["backfill"]["started_utc_ms"]; t_click = time.time()
        await ev(f"document.querySelector('{BTN}').click(), 1")
        # a previous backfill's 'Backfill done' card may still be on screen: wait for a NEW run (started later than before the click) to finish, in the API and in the UI
        while time.time() - t_click < 240:
            b = api("/api/vm/faces/status")["indexer"]["backfill"]
            if b["started_utc_ms"] > bf0 and b["state"] not in ("running", "queued", "starting"): break
            await asyncio.sleep(2)
        facts["backfill_api"] = b; facts["backfill_seconds"] = round(time.time() - t_click, 1)
        done = b["started_utc_ms"] > bf0 and b["state"] == "done" and b["total"] > 0 and await wait_for("(()=>{const e=document.querySelector('[data-role=face-backfill-state]');return !!e&&/Backfill done: %d\\/%d/.test(e.innerText)})()" % (b["done"], b["total"]), 60)
        txt = await ev("(document.querySelector('[data-role=face-backfill-state]')||{innerText:''}).innerText"); facts["backfill_state_text"] = txt
        check(f"the scoped backfill of {SYN} runs from the dashboard and finishes", done, txt)
        bodies = [json.loads(b) for b in await ev("window.__bf")]
        check("the only request the page sent names exactly one synthetic session and a limit, nothing else", bodies == [{"session_id": SYN, "limit": 50}], bodies)
        st1 = api("/api/vm/faces/status")["indexer"]; after = api("/api/vm/faces?limit=1&session_id=" + SYN)["total"]
        facts.update(faces_before=before, faces_after=after, frames_processed_before=st0["frames_processed"], frames_processed_after=st1["frames_processed"])
        check("the synthetic session was indexed by the manual action (more frames processed and more observations than before; no failure reported)", st1["frames_failed"] == 0 and st1["db_errors"] == 0 and after > before and st1["frames_processed"] > st0["frames_processed"], (st0, st1, before, after))
        sess_all = {f["session_id"] for f in api("/api/vm/faces?limit=100")["faces"]}
        check("every indexed observation on the player belongs to a synth- session", all(s.startswith("synth-") for s in sess_all), sess_all)
        await shot("scope_ui_2_synthetic_backfill_done")
        check("no browser console error or exception", not logs, logs[:3])
    for pr in procs:
        pr.send_signal(signal.SIGTERM)
    json.dump(facts, open(f"{OUT}/facts.json", "w"), indent=1)
    print("RESULT", "PASS" if all(results) else "FAIL", f"{sum(results)}/{len(results)}")
    sys.exit(0 if all(results) else 1)

asyncio.run(main())
