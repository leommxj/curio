package main

import (
	"bytes"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/subtle"
	_ "embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"
)

const requestBodyLimit = 16 * 1024
const requestMessageLimit = 20 * 1024
const responseMessageLimit = 256 * 1024

type requestMeta struct {
	ID      uint32            `json:"id"`
	Method  string            `json:"method"`
	Path    string            `json:"path"`
	Headers map[string]string `json:"headers"`
}
type responseMeta struct {
	ID      uint32            `json:"id"`
	Status  int               `json:"status"`
	Headers map[string]string `json:"headers"`
}
type response struct {
	meta responseMeta
	body []byte
}
type session struct {
	conn    *websocket.Conn
	done    chan struct{}
	once    sync.Once
	write   chan struct{}
	mu      sync.Mutex
	pending map[uint32]chan response
	nextID  uint32
	ready   bool
}

func (s *session) close() { s.once.Do(func() { close(s.done); s.conn.Close() }) }
func (s *session) read(r *relay) {
	defer s.close()
	s.conn.SetReadLimit(responseMessageLimit)
	for {
		kind, data, err := s.conn.ReadMessage()
		if err != nil {
			return
		}
		if kind == websocket.TextMessage {
			var c credentials
			if json.Unmarshal(data, &c) != nil {
				return
			}
			r.mu.Lock()
			if r.device == s {
				r.credentials = c
				s.ready = true
			}
			r.mu.Unlock()
			continue
		}
		if kind != websocket.BinaryMessage {
			return
		}
		line, body, ok := bytes.Cut(data, []byte{'\n'})
		var meta responseMeta
		if !ok || json.Unmarshal(line, &meta) != nil || meta.ID == 0 || meta.Status < 200 || meta.Status > 599 {
			return
		}
		s.mu.Lock()
		pending := s.pending[meta.ID]
		delete(s.pending, meta.ID)
		s.mu.Unlock()
		if pending != nil {
			pending <- response{meta, body}
		}
	}
}

type relay struct {
	token       string
	timeout     time.Duration
	mu          sync.Mutex
	device      *session
	management  chan struct{}
	collectors  chan struct{}
	credentials credentials
}

func newRelay(token string, timeout time.Duration) *relay {
	return &relay{token: token, timeout: timeout, management: make(chan struct{}, 5), collectors: make(chan struct{}, 6)}
}

type credentials struct {
	Admin     string `json:"admin_token"`
	Collector string `json:"collector_token"`
}

func equal(a, b string) bool { return a != "" && subtle.ConstantTimeCompare([]byte(a), []byte(b)) == 1 }
func (r *relay) signature(value string) string {
	h := hmac.New(sha256.New, []byte(r.token))
	h.Write([]byte(value))
	return hex.EncodeToString(h.Sum(nil))
}
func (r *relay) cookieName() string { return "__Host-curio_" + r.signature("cookie-name")[:16] }
func (r *relay) setCookie(w http.ResponseWriter, token string) {
	c := &http.Cookie{Name: r.cookieName(), Value: r.signature("admin:" + token), Path: "/", Secure: true, HttpOnly: true, SameSite: http.SameSiteStrictMode}
	if token == "" {
		c.Value = ""
		c.MaxAge = -1
	}
	http.SetCookie(w, c)
}
func sameOrigin(req *http.Request) bool {
	return strings.EqualFold(req.Header.Get("Origin"), "https://"+req.Host)
}

//go:embed login.html
var loginHTML string

func loginPage(w http.ResponseWriter, status int, message string) {
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Security-Policy", "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'")
	w.WriteHeader(status)
	io.WriteString(w, strings.ReplaceAll(loginHTML, "{{message}}", message))
}
func (r *relay) ServeHTTP(w http.ResponseWriter, req *http.Request) {
	if req.URL.Path == "/relay" {
		r.connect(w, req)
		return
	}
	r.mu.Lock()
	s := r.device
	c := r.credentials
	if s != nil && !s.ready {
		s = nil
	}
	r.mu.Unlock()
	if req.URL.Path == "/login" || req.URL.Path == "/logout" {
		if req.Method == "GET" && req.URL.Path == "/login" {
			loginPage(w, 200, "")
			return
		}
		if req.Method != "POST" {
			w.WriteHeader(405)
			return
		}
		if !sameOrigin(req) {
			http.Error(w, "forbidden", 403)
			return
		}
		if req.URL.Path == "/logout" {
			r.setCookie(w, "")
			http.Redirect(w, req, "/login", 303)
			return
		}
		if c.Admin == "" {
			loginPage(w, 503, "设备尚未连接，请稍后重试")
			return
		}
		req.Body = http.MaxBytesReader(w, req.Body, 1024)
		if req.ParseForm() != nil || !equal(c.Admin, req.PostForm.Get("token")) {
			loginPage(w, 401, "管理 Token 无效")
			return
		}
		r.setCookie(w, c.Admin)
		http.Redirect(w, req, "/", 303)
		return
	}
	if c.Admin == "" {
		http.Error(w, "device unavailable", 503)
		return
	}
	collector := req.URL.Path == "/api/v2/snapshot"
	token := c.Admin
	authorized := false
	if collector {
		if req.Method != "POST" {
			w.WriteHeader(405)
			return
		}
		token = c.Collector
		authorized = token != "" && equal(req.Header.Get("Authorization"), "Bearer "+token)
	} else {
		cookie, err := req.Cookie(r.cookieName())
		authorized = err == nil && equal(cookie.Value, r.signature("admin:"+c.Admin))
	}
	if !authorized {
		if !collector && req.Method == "GET" && (req.URL.Path == "/" || req.URL.Path == "/index.html") {
			http.Redirect(w, req, "/login", 303)
		} else {
			http.Error(w, "unauthorized", 401)
		}
		return
	}
	if !collector && req.Method != "GET" && req.Method != "HEAD" && req.Method != "OPTIONS" && !sameOrigin(req) {
		http.Error(w, "forbidden", 403)
		return
	}
	admitted := r.management
	if collector {
		admitted = r.collectors
	}
	select {
	case admitted <- struct{}{}:
		defer func() { <-admitted }()
	default:
		http.Error(w, "device busy", 503)
		return
	}
	body, err := io.ReadAll(http.MaxBytesReader(w, req.Body, requestBodyLimit))
	if err != nil {
		http.Error(w, "request body too large", 413)
		return
	}
	headers := map[string]string{"Authorization": "Bearer " + token}
	for _, name := range []string{"Content-Type", "If-Match"} {
		if v := req.Header.Get(name); v != "" {
			headers[name] = v
		}
	}
	result, status := r.forward(req.Context(), s, requestMeta{Method: req.Method, Path: req.URL.RequestURI(), Headers: headers}, body)
	if status != 0 {
		http.Error(w, http.StatusText(status), status)
		return
	}
	for _, name := range []string{"Content-Type", "Content-Encoding", "Cache-Control", "X-Content-Type-Options", "Content-Security-Policy", "ETag", "Location", "WWW-Authenticate"} {
		if value := result.meta.Headers[name]; value != "" {
			w.Header().Set(name, value)
		}
	}
	w.WriteHeader(result.meta.Status)
	w.Write(result.body)
}
func (r *relay) forward(parent context.Context, s *session, meta requestMeta, body []byte) (response, int) {
	var empty response
	if s == nil {
		return empty, 503
	}
	ctx, cancel := context.WithTimeout(parent, r.timeout)
	defer cancel()
	pending := make(chan response, 1)
	s.mu.Lock()
	s.nextID++
	if s.nextID == 0 {
		s.mu.Unlock()
		s.close()
		return empty, 503
	}
	meta.ID = s.nextID
	s.pending[meta.ID] = pending
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		delete(s.pending, meta.ID)
		s.mu.Unlock()
	}()
	metadata, _ := json.Marshal(meta)
	data := append(append(metadata, '\n'), body...)
	if len(data) > requestMessageLimit {
		return empty, 413
	}
	select {
	case s.write <- struct{}{}:
	case <-s.done:
		return empty, 503
	case <-ctx.Done():
		return empty, 504
	}
	select {
	case <-s.done:
		<-s.write
		return empty, 503
	case <-ctx.Done():
		<-s.write
		return empty, 504
	default:
	}
	deadline, _ := ctx.Deadline()
	s.conn.SetWriteDeadline(deadline)
	err := s.conn.WriteMessage(websocket.BinaryMessage, data)
	<-s.write
	if err != nil {
		s.close()
		return empty, 503
	}
	select {
	case result := <-pending:
		return result, 0
	case <-s.done:
		return empty, 503
	case <-ctx.Done():
		return empty, 504
	}
}
func (r *relay) connect(w http.ResponseWriter, req *http.Request) {
	if !equal(req.Header.Get("Authorization"), "Bearer "+r.token) {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	conn, err := (&websocket.Upgrader{}).Upgrade(w, req, nil)
	if err != nil {
		return
	}
	s := &session{conn: conn, done: make(chan struct{}), write: make(chan struct{}, 1), pending: make(map[uint32]chan response)}
	r.mu.Lock()
	old := r.device
	r.device = s
	r.mu.Unlock()
	if old != nil {
		old.close()
	}
	s.read(r)
	r.mu.Lock()
	if r.device == s {
		r.device = nil
	}
	r.mu.Unlock()
}
func main() {
	listen := flag.String("listen", ":10888", "HTTPS listen address")
	cert := flag.String("cert", "", "TLS certificate PEM file")
	key := flag.String("key", "", "TLS private key PEM file")
	tokenFile := flag.String("token-file", "", "device bearer token file")
	flag.Parse()
	if err := run(*listen, *cert, *key, *tokenFile); err != nil {
		log.Fatal(err)
	}
}
func run(listen, cert, key, tokenFile string) error {
	if cert == "" || key == "" || tokenFile == "" {
		return errors.New("-cert, -key and -token-file are required")
	}
	data, err := os.ReadFile(tokenFile)
	if err != nil {
		return fmt.Errorf("read token: %w", err)
	}
	token := strings.TrimSpace(string(data))
	valid := len(token) >= 16 && len(token) <= 128
	for i := range token {
		valid = valid && token[i] >= 0x21 && token[i] <= 0x7e
	}
	if !valid {
		return errors.New("relay token must be 16–128 printable ASCII bytes without spaces")
	}
	server := &http.Server{Addr: listen, Handler: newRelay(token, 30*time.Second), ReadHeaderTimeout: 10 * time.Second, ReadTimeout: 30 * time.Second, WriteTimeout: 65 * time.Second, IdleTimeout: 60 * time.Second, MaxHeaderBytes: 8192}
	return server.ListenAndServeTLS(cert, key)
}
