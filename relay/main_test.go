package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"io"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func setup(t *testing.T) (*relay, *httptest.Server) {
	t.Helper()
	r := newRelay("test-device-token", time.Second)
	server := httptest.NewTLSServer(r)
	jar, _ := cookiejar.New(nil)
	server.Client().Jar = jar
	server.Client().CheckRedirect = func(req *http.Request, via []*http.Request) error { return http.ErrUseLastResponse }
	t.Cleanup(func() {
		r.mu.Lock()
		s := r.device
		r.mu.Unlock()
		if s != nil {
			s.close()
		}
		server.Close()
	})
	return r, server
}
func device(t *testing.T, r *relay, server *httptest.Server) *websocket.Conn {
	t.Helper()
	r.mu.Lock()
	old := r.device
	r.mu.Unlock()
	dialer := websocket.Dialer{TLSClientConfig: &tls.Config{InsecureSkipVerify: true}}
	conn, _, err := dialer.Dial("wss"+strings.TrimPrefix(server.URL, "https")+"/relay", http.Header{"Authorization": []string{"Bearer " + r.token}})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { conn.Close() })
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		r.mu.Lock()
		registered := r.device != nil && r.device != old
		r.mu.Unlock()
		if registered {
			return conn
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatal("device not registered")
	return nil
}
func syncCredentials(t *testing.T, r *relay, conn *websocket.Conn, c credentials) {
	t.Helper()
	if err := conn.WriteJSON(c); err != nil {
		t.Fatal(err)
	}
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		r.mu.Lock()
		ready := r.device != nil && r.device.ready && r.credentials == c
		r.mu.Unlock()
		if ready {
			return
		}
		time.Sleep(time.Millisecond)
	}
	t.Fatal("device credentials not synchronized")
}
func status(t *testing.T, client *http.Client, req *http.Request, want int) *http.Response {
	t.Helper()
	res, err := client.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	io.Copy(io.Discard, res.Body)
	if res.StatusCode != want {
		t.Fatalf("%s %s: status %d, want %d", req.Method, req.URL.Path, res.StatusCode, want)
	}
	return res
}
func login(t *testing.T, server *httptest.Server, token string) *http.Response {
	t.Helper()
	req, _ := http.NewRequest("POST", server.URL+"/login", strings.NewReader(url.Values{"token": {token}}.Encode()))
	req.Header.Set("Origin", server.URL)
	req.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	return status(t, server.Client(), req, 303)
}
func readRequest(t *testing.T, conn *websocket.Conn) (requestMeta, []byte) {
	t.Helper()
	conn.SetReadDeadline(time.Now().Add(2 * time.Second))
	kind, data, err := conn.ReadMessage()
	if err != nil {
		t.Fatal(err)
	}
	line, body, ok := bytes.Cut(data, []byte{'\n'})
	var meta requestMeta
	if kind != websocket.BinaryMessage || !ok || json.Unmarshal(line, &meta) != nil || meta.ID == 0 {
		t.Fatalf("invalid request %q", data)
	}
	return meta, body
}
func reply(t *testing.T, conn *websocket.Conn, id uint32, status int, headers map[string]string, body []byte) {
	t.Helper()
	meta, _ := json.Marshal(responseMeta{ID: id, Status: status, Headers: headers})
	if err := conn.WriteMessage(websocket.BinaryMessage, append(append(meta, '\n'), body...)); err != nil {
		t.Fatal(err)
	}
}

type result struct {
	status int
	body   string
	header http.Header
}

func request(t *testing.T, client *http.Client, req *http.Request) <-chan result {
	t.Helper()
	out := make(chan result, 1)
	go func() {
		res, err := client.Do(req)
		if err != nil {
			if req.Context().Err() == nil {
				t.Error(err)
			}
			out <- result{}
			return
		}
		defer res.Body.Close()
		body, err := io.ReadAll(res.Body)
		if err != nil {
			t.Error(err)
		}
		out <- result{res.StatusCode, string(body), res.Header}
	}()
	return out
}
func TestTLSRoundtrip(t *testing.T) {
	r, server := setup(t)
	dialer := websocket.Dialer{TLSClientConfig: &tls.Config{InsecureSkipVerify: true}}
	_, res, err := dialer.Dial("wss"+strings.TrimPrefix(server.URL, "https")+"/relay", nil)
	if err == nil || res.StatusCode != http.StatusUnauthorized {
		t.Fatal("unauthenticated device accepted")
	}
	res.Body.Close()
	conn := device(t, r, server)
	syncCredentials(t, r, conn, credentials{"admin-token", "collector-token"})
	for _, tc := range []struct {
		method, path, origin, bearer string
		want                         int
	}{
		{"GET", "/", "", "", 303},
		{"GET", "/api/v2/state", "", "admin-token", 401},
		{"POST", "/api/v2/snapshot", "", "admin-token", 401},
		{"GET", "/api/v2/snapshot", "", "collector-token", 405},
		{"POST", "/login", server.URL + ":1", "", 403},
	} {
		q, _ := http.NewRequest(tc.method, server.URL+tc.path, nil)
		q.Header.Set("Origin", tc.origin)
		q.Header.Set("Authorization", "Bearer "+tc.bearer)
		status(t, server.Client(), q, tc.want)
	}
	out := login(t, server, "admin-token")
	cookie := out.Cookies()[0]
	if !cookie.Secure || !cookie.HttpOnly || cookie.SameSite != http.SameSiteStrictMode || cookie.Path != "/" {
		t.Fatal("cookie flags")
	}
	q, _ := http.NewRequest("POST", server.URL+"/api/v2/config", nil)
	q.Header.Set("Origin", server.URL+":1")
	status(t, server.Client(), q, 403)
	requestBody := []byte{0, 255, '\n', 10}
	q, _ = http.NewRequest("POST", server.URL+"/api/v2/config?q=1", bytes.NewReader(requestBody))
	q.Header.Set("Authorization", "Bearer ignored")
	q.Header.Set("Origin", server.URL)
	q.Header.Set("If-Match", "\"old\"")
	q.Header.Set("Content-Type", "application/octet-stream")
	q.Header.Set("Accept-Encoding", "gzip")
	q.Header.Set("X-Not-Forwarded", "ignored")
	pending := request(t, server.Client(), q)
	meta, body := readRequest(t, conn)
	if meta.Method != "POST" || meta.Path != "/api/v2/config?q=1" || meta.Headers["Authorization"] != "Bearer admin-token" || meta.Headers["If-Match"] != "\"old\"" || meta.Headers["Content-Type"] != "application/octet-stream" || len(meta.Headers) != 3 || !bytes.Equal(body, requestBody) {
		t.Fatalf("unexpected request: %+v %x", meta, body)
	}
	replyBody := []byte{31, 139, 0, 255}
	reply(t, conn, meta.ID, 201, map[string]string{"ETag": "\"new\"", "Content-Encoding": "gzip", "Cache-Control": "no-cache", "Content-Security-Policy": "default-src 'self'", "Set-Cookie": "ignored", "X-Unsupported": "ignored"}, replyBody)
	if got := <-pending; got.status != 201 || got.body != string(replyBody) || got.header.Get("ETag") != "\"new\"" || got.header.Get("Content-Encoding") != "gzip" || got.header.Get("Cache-Control") != "no-cache" || got.header.Get("Content-Security-Policy") != "default-src 'self'" || got.header.Get("Set-Cookie") != "" || got.header.Get("X-Unsupported") != "" {
		t.Fatalf("unexpected response: %+v", got)
	}
	q, _ = http.NewRequest("PUT", server.URL+"/api/v2/config", strings.NewReader(`{"admin_token":"new-admin"}`))
	q.Header.Set("Origin", server.URL)
	pending = request(t, server.Client(), q)
	meta, _ = readRequest(t, conn)
	syncCredentials(t, r, conn, credentials{"new-admin", "collector-token"})
	reply(t, conn, meta.ID, 200, nil, nil)
	if got := <-pending; got.status != 200 || got.header.Get("Set-Cookie") != "" {
		t.Fatalf("rotation response: %+v", got)
	}
	q, _ = http.NewRequest("GET", server.URL+"/api/v2/state", nil)
	status(t, server.Client(), q, 401)
	login(t, server, "new-admin")
	plain := *server.Client()
	plain.Jar = nil
	q, _ = http.NewRequest("POST", server.URL+"/api/v2/snapshot", nil)
	status(t, server.Client(), q, 401)
	q.Header.Set("Authorization", "Bearer collector-token")
	collector := request(t, &plain, q)
	meta, _ = readRequest(t, conn)
	if meta.Headers["Authorization"] != "Bearer collector-token" {
		t.Fatal("collector credential not forwarded")
	}
	reply(t, conn, meta.ID, 204, nil, nil)
	if got := <-collector; got.status != 204 {
		t.Fatalf("collector response: %+v", got)
	}
	q, _ = http.NewRequest("POST", server.URL+"/logout", nil)
	q.Header.Set("Origin", server.URL)
	out = status(t, server.Client(), q, 303)
	if out.Cookies()[0].MaxAge != -1 {
		t.Fatal("logout failed")
	}
}
func TestConcurrentResponsesAndCancellation(t *testing.T) {
	r, server := setup(t)
	conn := device(t, r, server)
	syncCredentials(t, r, conn, credentials{"admin-token", "collector-token"})
	login(t, server, "admin-token")
	q, _ := http.NewRequest("GET", server.URL+"/first", nil)
	first := request(t, server.Client(), q)
	a, _ := readRequest(t, conn)
	q, _ = http.NewRequest("GET", server.URL+"/second", nil)
	second := request(t, server.Client(), q)
	b, _ := readRequest(t, conn)
	if b.ID <= a.ID {
		t.Fatal("request ids did not increase")
	}
	reply(t, conn, b.ID, 200, nil, []byte("second"))
	if got := <-second; got.status != 200 || got.body != "second" {
		t.Fatalf("second response: %+v", got)
	}
	reply(t, conn, a.ID, 200, nil, []byte("first"))
	if got := <-first; got.status != 200 || got.body != "first" {
		t.Fatalf("first response: %+v", got)
	}
	var admitted []<-chan result
	var ids []uint32
	for _, class := range []struct {
		method, path, token string
		limit               int
	}{{"GET", "/management", "", 5}, {"POST", "/api/v2/snapshot", "collector-token", 6}} {
		for i := 0; i < class.limit; i++ {
			q, _ = http.NewRequest(class.method, server.URL+class.path, nil)
			q.Header.Set("Authorization", "Bearer "+class.token)
			admitted = append(admitted, request(t, server.Client(), q))
			meta, _ := readRequest(t, conn)
			ids = append(ids, meta.ID)
		}
		q, _ = http.NewRequest(class.method, server.URL+class.path, nil)
		q.Header.Set("Authorization", "Bearer "+class.token)
		status(t, server.Client(), q, 503)
	}
	for i := len(ids) - 1; i >= 0; i-- {
		reply(t, conn, ids[i], 204, nil, nil)
	}
	for _, pending := range admitted {
		if got := <-pending; got.status != 204 {
			t.Fatalf("admitted response: %+v", got)
		}
	}
	ctx, cancel := context.WithCancel(context.Background())
	q, _ = http.NewRequestWithContext(ctx, "GET", server.URL+"/cancelled", nil)
	cancelled := request(t, server.Client(), q)
	a, _ = readRequest(t, conn)
	cancel()
	<-cancelled
	r.mu.Lock()
	session := r.device
	r.mu.Unlock()
	deadline := time.Now().Add(time.Second)
	for {
		session.mu.Lock()
		remaining := len(session.pending)
		session.mu.Unlock()
		if remaining == 0 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("cancelled request still pending")
		}
		time.Sleep(time.Millisecond)
	}
	reply(t, conn, a.ID, 200, nil, []byte("late cancelled response"))
	q, _ = http.NewRequest("GET", server.URL+"/timeout", nil)
	timedOut := request(t, server.Client(), q)
	a, _ = readRequest(t, conn)
	if got := <-timedOut; got.status != 504 {
		t.Fatalf("timeout response: %+v", got)
	}
	reply(t, conn, a.ID, 200, nil, []byte("late timeout response"))
	reply(t, conn, a.ID+100, 200, nil, nil)
	q, _ = http.NewRequest("GET", server.URL+"/recovered", nil)
	recovered := request(t, server.Client(), q)
	b, _ = readRequest(t, conn)
	reply(t, conn, b.ID, 200, nil, []byte("recovered"))
	if got := <-recovered; got.status != 200 || got.body != "recovered" {
		t.Fatalf("recovery response: %+v", got)
	}
}
func TestDisconnectReplacementAndRecovery(t *testing.T) {
	r, server := setup(t)
	q, _ := http.NewRequest("GET", server.URL+"/api/v2/state", nil)
	status(t, server.Client(), q, 503)
	old := device(t, r, server)
	syncCredentials(t, r, old, credentials{"admin-token", "collector-token"})
	login(t, server, "admin-token")
	q, _ = http.NewRequest("GET", server.URL+"/first", nil)
	first := request(t, server.Client(), q)
	readRequest(t, old)
	q, _ = http.NewRequest("GET", server.URL+"/second", nil)
	second := request(t, server.Client(), q)
	readRequest(t, old)
	current := device(t, r, server)
	for _, pending := range []<-chan result{first, second} {
		if got := <-pending; got.status != 503 {
			t.Fatalf("replaced response: %+v", got)
		}
	}
	q, _ = http.NewRequest("GET", server.URL+"/api/v2/state", nil)
	status(t, server.Client(), q, 503)
	syncCredentials(t, r, current, credentials{"admin-token", "collector-token"})
	q, _ = http.NewRequest("GET", server.URL+"/first", nil)
	first = request(t, server.Client(), q)
	readRequest(t, current)
	q, _ = http.NewRequest("GET", server.URL+"/second", nil)
	second = request(t, server.Client(), q)
	readRequest(t, current)
	current.Close()
	for _, pending := range []<-chan result{first, second} {
		if got := <-pending; got.status != 503 {
			t.Fatalf("disconnected response: %+v", got)
		}
	}
	q, _ = http.NewRequest("POST", server.URL+"/api/v2/snapshot", nil)
	q.Header.Set("Authorization", "Bearer wrong-token")
	status(t, server.Client(), q, 401)
	q.Header.Set("Authorization", "Bearer collector-token")
	status(t, server.Client(), q, 503)
	current = device(t, r, server)
	syncCredentials(t, r, current, credentials{"admin-token", "collector-token"})
	q, _ = http.NewRequest("GET", server.URL+"/recovered", nil)
	recovered := request(t, server.Client(), q)
	meta, _ := readRequest(t, current)
	reply(t, current, meta.ID, 204, nil, nil)
	if got := <-recovered; got.status != 204 {
		t.Fatalf("recovered response: %+v", got)
	}
}
