package main

import (
	"bytes"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
)

type seen struct {
	n      int
	cookie string
	tokHdr string
	bodyN  int
}

func upstream(t *testing.T) (*httptest.Server, *seen) {
	s := &seen{}
	ts := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		s.n++
		s.cookie = r.Header.Get("Cookie")
		s.tokHdr = r.Header.Get("X-VM-Token")
		b, _ := io.ReadAll(r.Body)
		s.bodyN = len(b)
		w.Write([]byte(`{"ok":true}`))
	}))
	t.Cleanup(ts.Close)
	return ts, s
}

func handler(t *testing.T, token string) (http.Handler, *seen) {
	ts, s := upstream(t)
	u, _ := url.Parse(ts.URL)
	return newVMHandler(u, token, ""), s
}

func do(h http.Handler, method, path string, body []byte, hdr map[string]string) *httptest.ResponseRecorder {
	r := httptest.NewRequest(method, path, bytes.NewReader(body))
	r.Host = "dash.local:20300"
	for k, v := range hdr {
		r.Header.Set(k, v)
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}

var okOrigin = map[string]string{"Origin": "http://dash.local:20300"}

func TestMethodPathAllowList(t *testing.T) {
	h, s := handler(t, "")
	if w := do(h, "GET", "/api/vm/status", nil, nil); w.Code != 200 {
		t.Fatalf("GET status: %d", w.Code)
	}
	for _, c := range []struct{ m, p string }{
		{"PUT", "/api/vm/status"}, {"DELETE", "/api/vm/frames/1"}, {"PATCH", "/api/vm/search/image"},
		{"POST", "/api/vm/status"}, {"POST", "/api/vm/frames/1"},
	} {
		if w := do(h, c.m, c.p, nil, okOrigin); w.Code != 405 {
			t.Errorf("%s %s: got %d want 405", c.m, c.p, w.Code)
		}
	}
	n := s.n
	if w := do(h, "POST", "/api/vm/search/frame?frame_id=1", nil, okOrigin); w.Code != 200 {
		t.Fatalf("POST search: %d", w.Code)
	}
	if s.n != n+1 {
		t.Fatal("search POST not proxied")
	}
}

func TestObjectEndpointsPostPolicy(t *testing.T) {
	h, s := handler(t, "")
	for _, p := range []string{"/api/vm/objects", "/api/vm/objects/search"} {
		n := s.n
		if w := do(h, "POST", p, []byte(`{"frame_id":1}`), okOrigin); w.Code != 200 || s.n != n+1 {
			t.Errorf("POST %s: %d", p, w.Code)
		}
		if w := do(h, "POST", p, []byte(`{}`), nil); w.Code != 403 {
			t.Errorf("POST %s without origin: %d", p, w.Code)
		}
		if w := do(h, "POST", p, make([]byte, vmObjMaxBody+1), okOrigin); w.Code != 413 {
			t.Errorf("POST %s oversize: %d", p, w.Code)
		}
	}
	for _, p := range []string{"/api/vm/objects/1", "/api/vm/objects/1/image", "/api/vm/objects/search/x"} {
		if w := do(h, "POST", p, []byte("{}"), okOrigin); w.Code != 405 {
			t.Errorf("POST %s: got %d want 405", p, w.Code)
		}
	}
	if w := do(h, "DELETE", "/api/vm/objects/1", nil, okOrigin); w.Code != 405 {
		t.Errorf("DELETE: %d", w.Code)
	}
	if w := do(h, "GET", "/api/vm/objects/1/image", nil, nil); w.Code != 200 {
		t.Errorf("GET image: %d", w.Code)
	}
}

func TestDisplaySearchRoute(t *testing.T) {
	h, _ := handler(t, "")
	p := "/api/pop/search/display?top_k=5"
	if w := do(h, "POST", p, []byte("x"), nil); w.Code != 403 {
		t.Errorf("no origin: %d", w.Code)
	}
	if w := do(h, "POST", p, []byte("x"), map[string]string{"Origin": "http://evil.example"}); w.Code != 403 {
		t.Errorf("evil origin: %d", w.Code)
	}
	if w := do(h, "POST", p, []byte("x"), okOrigin); w.Code != 200 {
		t.Errorf("same-origin upload: %d", w.Code)
	}
	if w := do(h, "POST", "/api/pop/search/other", []byte("x"), okOrigin); w.Code != 405 {
		t.Errorf("other search route must stay closed: %d", w.Code)
	}
	if w := do(h, "PUT", "/api/pop/search/display", []byte("x"), okOrigin); w.Code != 405 {
		t.Errorf("PUT: %d", w.Code)
	}
	big := make([]byte, 9<<20)
	if w := do(h, "POST", "/api/pop/search/display", big, okOrigin); w.Code != 413 {
		t.Errorf("oversize reference: %d", w.Code)
	}
}

func TestOriginCheck(t *testing.T) {
	h, _ := handler(t, "")
	p := "/api/vm/search/image"
	if w := do(h, "POST", p, []byte("x"), nil); w.Code != 403 {
		t.Errorf("no origin: %d", w.Code)
	}
	if w := do(h, "POST", p, []byte("x"), map[string]string{"Origin": "http://evil.example"}); w.Code != 403 {
		t.Errorf("evil origin: %d", w.Code)
	}
	if w := do(h, "POST", p, []byte("x"), map[string]string{"Referer": "http://dash.local:20300/#search"}); w.Code != 200 {
		t.Errorf("referer ok: %d", w.Code)
	}
	if w := do(h, "POST", p, []byte("x"), okOrigin); w.Code != 200 {
		t.Errorf("origin ok: %d", w.Code)
	}
}

func TestTokenRequiredAndStripped(t *testing.T) {
	h, s := handler(t, "s3cret")
	if w := do(h, "GET", "/api/vm/status", nil, nil); w.Code != 401 {
		t.Fatalf("no token: %d", w.Code)
	}
	if w := do(h, "GET", "/api/vm/status", nil, map[string]string{"X-VM-Token": "bad"}); w.Code != 401 {
		t.Fatalf("bad token: %d", w.Code)
	}
	w := do(h, "GET", "/api/vm/status", nil, map[string]string{"X-VM-Token": "s3cret", "Cookie": "vm_token=s3cret; other=1"})
	if w.Code != 200 {
		t.Fatalf("good token: %d", w.Code)
	}
	if s.tokHdr != "" || strings.Contains(s.cookie, "vm_token") || s.cookie != "other=1" {
		t.Errorf("credentials leaked upstream: hdr=%q cookie=%q", s.tokHdr, s.cookie)
	}
	if w := do(h, "GET", "/api/vm/status", nil, map[string]string{"Cookie": "vm_token=s3cret"}); w.Code != 200 {
		t.Fatalf("cookie token: %d", w.Code)
	}
	// auth endpoint
	w = do(h, "GET", "/api/vm/auth", nil, nil)
	if w.Code != 200 || !strings.Contains(w.Body.String(), `"required":true`) || !strings.Contains(w.Body.String(), `"authenticated":false`) {
		t.Errorf("auth GET: %d %s", w.Code, w.Body)
	}
	if w := do(h, "POST", "/api/vm/auth", []byte(`{"token":"nope"}`), okOrigin); w.Code != 401 {
		t.Errorf("auth bad: %d", w.Code)
	}
	if w := do(h, "POST", "/api/vm/auth", []byte(`{"token":"s3cret"}`), nil); w.Code != 403 {
		t.Errorf("auth no origin: %d", w.Code)
	}
	w = do(h, "POST", "/api/vm/auth", []byte(`{"token":"s3cret"}`), okOrigin)
	c := w.Header().Get("Set-Cookie")
	if w.Code != 200 || !strings.Contains(c, "vm_token=s3cret") || !strings.Contains(c, "HttpOnly") || !strings.Contains(c, "SameSite=Strict") {
		t.Errorf("auth ok: %d cookie=%q", w.Code, c)
	}
}

func TestTokenOptional(t *testing.T) {
	h, _ := handler(t, "")
	if w := do(h, "GET", "/api/vm/status", nil, nil); w.Code != 200 {
		t.Fatalf("open: %d", w.Code)
	}
	w := do(h, "GET", "/api/vm/auth", nil, nil)
	if !strings.Contains(w.Body.String(), `"required":false`) || !strings.Contains(w.Body.String(), `"authenticated":true`) {
		t.Errorf("auth GET: %s", w.Body)
	}
}

func TestBodyCap(t *testing.T) {
	h, s := handler(t, "")
	big := make([]byte, vmMaxBody+1)
	if w := do(h, "POST", "/api/vm/search/image", big, okOrigin); w.Code != 413 {
		t.Errorf("oversize: %d", w.Code)
	}
	if s.n != 0 {
		t.Error("oversize reached upstream")
	}
	// Unknown Content-Length (chunked): cap enforced while streaming.
	r := httptest.NewRequest("POST", "/api/vm/search/image", io.NopCloser(bytes.NewReader(big)))
	r.ContentLength = -1
	r.Host = "dash.local:20300"
	r.Header.Set("Origin", "http://dash.local:20300")
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	if w.Code != 413 && w.Code != 502 {
		t.Errorf("streamed oversize: %d", w.Code)
	}
	ok := make([]byte, vmMaxBody)
	if w := do(h, "POST", "/api/vm/search/image", ok, okOrigin); w.Code != 200 || s.bodyN != vmMaxBody {
		t.Errorf("exact cap: %d body=%d", w.Code, s.bodyN)
	}
}

func TestUpstreamDown(t *testing.T) {
	ts, _ := upstream(t)
	u, _ := url.Parse(ts.URL)
	ts.Close()
	h := newVMHandler(u, "", "")
	w := do(h, "GET", "/api/vm/status", nil, nil)
	if w.Code != 502 || !strings.Contains(w.Body.String(), `"vm_api_unavailable"`) {
		t.Errorf("502 mapping: %d %s", w.Code, w.Body)
	}
}

func TestPopEndpointsPostPolicy(t *testing.T) {
	h, s := handler(t, "")
	allowed := []string{"/api/pop/media", "/api/pop/sessions", "/api/pop/media/ad-a/references/build", "/api/pop/sessions/s1/verify"}
	for _, p := range allowed {
		n := s.n
		if w := do(h, "POST", p, []byte(`{"expected_media_id":"ad-a"}`), okOrigin); w.Code != 200 || s.n != n+1 {
			t.Errorf("POST %s: %d", p, w.Code)
		}
		if w := do(h, "POST", p, []byte(`{}`), nil); w.Code != 403 {
			t.Errorf("POST %s without origin: %d", p, w.Code)
		}
		if w := do(h, "POST", p, make([]byte, vmObjMaxBody+1), okOrigin); w.Code != 413 {
			t.Errorf("POST %s oversize: %d", p, w.Code)
		}
	}
	for _, p := range []string{"/api/pop/status", "/api/pop/media/ad-a", "/api/pop/media/ad-a/references", "/api/pop/media/a/b/references/build",
		"/api/pop/sessions/s1", "/api/pop/sessions/s1/export", "/api/pop/sessions/s1/evidence/1/image", "/api/pop/sessions/export.csv", "/api/pop/sessions/verify"} {
		if w := do(h, "POST", p, []byte("{}"), okOrigin); w.Code != 405 {
			t.Errorf("POST %s: got %d want 405", p, w.Code)
		}
	}
	for _, m := range []string{"DELETE", "PUT", "PATCH"} {
		if w := do(h, m, "/api/pop/sessions/s1", nil, okOrigin); w.Code != 405 {
			t.Errorf("%s: %d", m, w.Code)
		}
	}
	if w := do(h, "GET", "/api/pop/sessions/s1/evidence/1/image", nil, nil); w.Code != 200 {
		t.Errorf("GET image: %d", w.Code)
	}
}

func TestStaticFilesRevalidate(t *testing.T) {
	h := revalidate(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.Write([]byte("x")) }))
	w := do(h, "GET", "/vm.js", nil, nil)
	if got := w.Header().Get("Cache-Control"); got != "no-cache" {
		t.Fatalf("static files must revalidate on every load, Cache-Control=%q", got)
	}
}

func TestDisplayPreviewIsGetOnlyAndProxied(t *testing.T) {
	h, seen := handler(t, "")
	if w := do(h, "GET", "/api/display/frame.jpg?after=3", nil, nil); w.Code != 200 || seen.n != 1 {
		t.Fatalf("GET must be proxied, got %d (upstream calls %d)", w.Code, seen.n)
	}
	for _, p := range []string{"/api/display/frame.jpg", "/api/display/status", "/api/display/anything"} {
		if w := do(h, "POST", p, []byte("x"), okOrigin); w.Code != 405 {
			t.Fatalf("POST %s must be refused (the preview has no write routes), got %d", p, w.Code)
		}
	}
	if seen.n != 1 {
		t.Fatalf("refused POSTs must not reach the upstream (calls %d)", seen.n)
	}
}

func TestVMPostAllowedAutoIndexingRoutes(t *testing.T) {
	for _, p := range []string{"/api/vm/objects/auto/backfill", "/api/vm/objects/auto/backfill/cancel"} {
		if !vmPostAllowed(p) {
			t.Errorf("POST %s should be allowed (bounded D4 backfill)", p)
		}
	}
	for _, p := range []string{"/api/vm/faces/detect", "/api/vm/faces/search", "/api/vm/faces/backfill", "/api/vm/faces/backfill/cancel", "/api/vm/faces/purge"} {
		if !vmPostAllowed(p) || !vmSmallBody(p) {
			t.Errorf("POST %s must be allowed with a small body (face search, display frames only)", p)
		}
	}
	for _, p := range []string{"/api/vm/faces/status", "/api/vm/faces", "/api/vm/faces/1", "/api/vm/faces/1/image", "/api/vm/faces/upload", "/api/vm/faces/search/image", "/api/vm/faces/detect/x", "/api/vm/faces/purge/all", "/api/vm/faces/enrol", "/api/vm/faces/identify"} {
		if vmPostAllowed(p) {
			t.Errorf("POST %s must be refused: face data is read-only through GET and there is no upload, enrolment or identification route", p)
		}
	}
	for _, p := range []string{"/api/vm/objects/auto/status", "/api/vm/objects/auto", "/api/vm/objects/auto/backfill/x", "/api/vm/objects/1/image", "/api/vm/status"} {
		if vmPostAllowed(p) {
			t.Errorf("POST %s must stay refused", p)
		}
	}
}

// ---- destructive face-data routes: the administrator boundary (synthetic tokens only)
func adminHandler(t *testing.T, token, admin string) (http.Handler, *seen) {
	ts, s := upstream(t)
	u, _ := url.Parse(ts.URL)
	return newVMHandler(u, token, admin), s
}

func TestFacePurgeIsRefusedWhenNoAdminCredentialIsConfigured(t *testing.T) {
	h, s := adminHandler(t, "", "")
	body := []byte(`{"session_id":"s1","scope":"faces","dry_run":false,"confirm":"purge session"}`)
	w := do(h, "POST", "/api/vm/faces/purge", body, okOrigin)
	if w.Code != 403 || !strings.Contains(w.Body.String(), "admin_disabled") {
		t.Errorf("no admin token configured must refuse every purge, even with the confirmation phrase and no viewer token: %d %s", w.Code, w.Body.String())
	}
	if s.n != 0 {
		t.Errorf("the refused request must not reach the upstream (%d)", s.n)
	}
}

func TestFacePurgeNeedsTheAdministratorCredentialNotTheViewerToken(t *testing.T) {
	h, s := adminHandler(t, "viewer-secret", "admin-secret")
	body := []byte(`{"all":true,"confirm":"delete all face data"}`)
	viewer := map[string]string{"Origin": "http://dash.local:20300", "X-VM-Token": "viewer-secret"}
	if w := do(h, "POST", "/api/vm/faces/purge", body, viewer); w.Code != 403 || !strings.Contains(w.Body.String(), "admin_required") {
		t.Errorf("a viewer with a valid viewer token must not purge: %d %s", w.Code, w.Body.String())
	}
	// the viewer token must not be accepted as the admin credential, and the admin credential must not be accepted in a cookie or the query string
	if w := do(h, "POST", "/api/vm/faces/purge", body, map[string]string{"Origin": "http://dash.local:20300", "X-VM-Token": "viewer-secret", "X-VM-Admin-Token": "viewer-secret"}); w.Code != 403 {
		t.Errorf("viewer token as admin credential: %d", w.Code)
	}
	if w := do(h, "POST", "/api/vm/faces/purge", body, map[string]string{"Origin": "http://dash.local:20300", "X-VM-Token": "viewer-secret", "Cookie": "admin=admin-secret; vm_admin_token=admin-secret"}); w.Code != 403 {
		t.Errorf("admin credential in a cookie must not work (an ambient credential would be CSRF-able): %d", w.Code)
	}
	if w := do(h, "POST", "/api/vm/faces/purge?admin=admin-secret", body, viewer); w.Code != 403 {
		t.Errorf("admin credential in the query string: %d", w.Code)
	}
	if s.n != 0 {
		t.Errorf("no refused request may reach the upstream (%d)", s.n)
	}
	// cross-origin with the right credentials is still refused (CSRF layer first)
	if w := do(h, "POST", "/api/vm/faces/purge", body, map[string]string{"Origin": "http://evil.example", "X-VM-Token": "viewer-secret", "X-VM-Admin-Token": "admin-secret"}); w.Code != 403 {
		t.Errorf("cross-origin: %d", w.Code)
	}
	// admin credential but no viewer token: still refused (401), the admin credential does not replace the dashboard login
	if w := do(h, "POST", "/api/vm/faces/purge", body, map[string]string{"Origin": "http://dash.local:20300", "X-VM-Admin-Token": "admin-secret"}); w.Code != 401 {
		t.Errorf("admin credential without the viewer login: %d", w.Code)
	}
	good := map[string]string{"Origin": "http://dash.local:20300", "X-VM-Token": "viewer-secret", "X-VM-Admin-Token": "admin-secret"}
	if w := do(h, "POST", "/api/vm/faces/purge", body, good); w.Code != 200 {
		t.Errorf("viewer login + admin credential + same origin: %d %s", w.Code, w.Body.String())
	}
	if s.n != 1 || s.tokHdr != "" {
		t.Errorf("exactly one request reached the upstream and the viewer token was stripped (%d, %q)", s.n, s.tokHdr)
	}
}

func TestOtherFaceRoutesAreNotAdminRoutes(t *testing.T) {
	h, _ := adminHandler(t, "", "admin-secret")
	for _, p := range []string{"/api/vm/faces/detect", "/api/vm/faces/search", "/api/vm/faces/backfill", "/api/vm/faces/backfill/cancel"} {
		if w := do(h, "POST", p, []byte(`{}`), okOrigin); w.Code != 200 {
			t.Errorf("%s should keep its viewer-level policy: %d", p, w.Code)
		}
	}
	if !vmAdminRoute("/api/vm/faces/purge") || vmAdminRoute("/api/vm/faces/search") {
		t.Error("only the purge route is an administrator route")
	}
}
