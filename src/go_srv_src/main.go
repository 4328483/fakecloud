// fakecloud: 车机本地假云端主服务（443 HTTPS）
package main

import (
	"crypto/md5"
	"crypto/tls"
	"embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

//go:embed payload.json fullchain.pem leaf.key
var embeddedFS embed.FS

var (
	featureRe = regexp.MustCompile(`(?i)/feature_configuration/?$`)
	stubRe    = regexp.MustCompile(`(?i)/(weather|stations|supercharger[^/]*|telemetry|maps?)(/|$)`)
)

type payloadStore struct {
	mu      sync.RWMutex
	data    []byte
	path    string
	modTime time.Time
}

func newPayloadStore(embedded []byte, path string) *payloadStore {
	s := &payloadStore{data: embedded, path: path}
	if path == "" {
		return s
	}
	data, err := readValidPayload(path)
	if err != nil {
		if !errors.Is(err, os.ErrNotExist) {
			log.Printf("[payload] WARN initial external load failed, using embedded: %v", err)
		}
		return s
	}
	s.data = data
	if st, err := os.Stat(path); err == nil {
		s.modTime = st.ModTime()
	}
	log.Printf("[payload] loaded %s bytes=%d md5=%s", path, len(data), md5Hex(data))
	return s
}

func readValidPayload(path string) ([]byte, error) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	trimmed := []byte(strings.TrimSpace(string(raw)))
	var obj map[string]interface{}
	if err := json.Unmarshal(trimmed, &obj); err != nil {
		return nil, err
	}
	return trimmed, nil
}

func (s *payloadStore) get() []byte {
	if s.path == "" {
		s.mu.RLock()
		data := s.data
		s.mu.RUnlock()
		return data
	}
	st, err := os.Stat(s.path)
	if err != nil {
		s.mu.RLock()
		data := s.data
		s.mu.RUnlock()
		return data
	}
	s.mu.RLock()
	same := st.ModTime().Equal(s.modTime)
	data := s.data
	s.mu.RUnlock()
	if same {
		return data
	}
	fresh, err := readValidPayload(s.path)
	if err != nil {
		log.Printf("[payload] WARN reload failed, keeping previous: %v", err)
		s.mu.RLock()
		data = s.data
		s.mu.RUnlock()
		return data
	}
	s.mu.Lock()
	s.data = fresh
	s.modTime = st.ModTime()
	s.mu.Unlock()
	log.Printf("[payload] reloaded %s bytes=%d md5=%s", s.path, len(fresh), md5Hex(fresh))
	s.mu.RLock()
	data = s.data
	s.mu.RUnlock()
	return data
}

func md5Hex(b []byte) string {
	sum := md5.Sum(b)
	return hex.EncodeToString(sum[:])
}

func shouldBlockSNI(s string) bool {
	s = strings.ToLower(strings.TrimSuffix(strings.TrimSpace(s), "."))
	return len(s) >= 7 && strings.HasPrefix(s, "api-ap-")
}

func isAPEHost(host string) bool {
	host = strings.ToLower(strings.TrimSuffix(strings.TrimSpace(host), "."))
	if len(host) >= 18 && strings.HasSuffix(host, ".ap.tesla.services") {
		return true
	}
	for _, prefix := range []string{
		"hermes-",
		"apf-api.",
		"telemetry-",
		"apmv3.",
		"x1.",
		"s3.",
		"apigateway-",
	} {
		if strings.HasPrefix(host, prefix) {
			return true
		}
	}
	return strings.Contains(host, "api-ap-")
}

func hostOnly(s string) string {
	s = strings.TrimSpace(s)
	if i := strings.IndexByte(s, '@'); i >= 0 {
		s = s[i+1:]
	}
	if h, _, err := net.SplitHostPort(s); err == nil {
		s = h
	} else if !strings.Contains(s, "]") {
		if i := strings.LastIndexByte(s, ':'); i >= 0 {
			if _, err := strconv.Atoi(s[i+1:]); err == nil {
				s = s[:i]
			}
		}
	}
	s = strings.Trim(s, "[]")
	s = strings.TrimSuffix(s, ".")
	return strings.ToLower(s)
}

func writeJSON(w http.ResponseWriter, r *http.Request, status int, body []byte, headers map[string]string) {
	h := w.Header()
	h.Set("Content-Type", "application/json")
	h.Set("Cache-Control", "no-store")
	for k, v := range headers {
		h.Set(k, v)
	}
	h.Set("Content-Length", strconv.FormatInt(int64(len(body)), 10))
	w.WriteHeader(status)
	if r.Method != "HEAD" {
		w.Write(body)
	}
}

type server struct {
	store *payloadStore
}

func (s *server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	host := hostOnly(r.Host)
	path := r.URL.Path
	if path == "" {
		path = "/"
	}
	reqBytes, _ := io.Copy(io.Discard, io.LimitReader(r.Body, 1<<20))
	remoteHost := r.RemoteAddr
	if h, _, err := net.SplitHostPort(remoteHost); err == nil {
		remoteHost = h
	}
	payload := s.store.get()
	checksum := md5Hex(payload)
	reqURL := "https://" + r.Host + path

	if featureRe.MatchString(path) {
		log.Printf("[HIT] %s %s %s req=%dB -> 200 %dB X-Checksum=%s", remoteHost, r.Method, reqURL, reqBytes, len(payload), checksum)
		writeJSON(w, r, http.StatusOK, payload, map[string]string{"X-Checksum": checksum})
		return
	}
	if isAPEHost(host) {
		log.Printf("[APE_BLOCKED] %s %s %s", remoteHost, r.Method, reqURL)
		writeJSON(w, r, http.StatusServiceUnavailable, []byte(`{"error":"ape_cloud_blocked"}`), map[string]string{"X-FSD-MITM": "ape-blocked"})
		return
	}
	if stubRe.MatchString(path) {
		log.Printf("[STUB] %s %s %s -> 200 {}", remoteHost, r.Method, reqURL)
		writeJSON(w, r, http.StatusOK, []byte("{}"), map[string]string{"X-FSD-Stub": "1"})
		return
	}
	log.Printf("[STUB503] %s %s %s", remoteHost, r.Method, reqURL)
	writeJSON(w, r, http.StatusServiceUnavailable, []byte("{}"), map[string]string{"X-FSD-Stub": "503"})
}

func main() {
	listen := flag.String("listen", "127.0.0.1:443", "listen address")
	payloadPath := flag.String("payload", "/home/tesla/fakecloud/payload.json", "optional external payload file (falls back to embedded payload)")
	flag.Parse()

	payloadRaw, err := embeddedFS.ReadFile("payload.json")
	if err != nil {
		log.Fatalf("[START-ERR] embedded payload missing: %v", err)
	}
	embeddedPayload := []byte(strings.TrimSpace(string(payloadRaw)))

	fullchain, err := embeddedFS.ReadFile("fullchain.pem")
	if err != nil {
		log.Fatalf("[START-ERR] embedded fullchain missing: %v", err)
	}
	leafKey, err := embeddedFS.ReadFile("leaf.key")
	if err != nil {
		log.Fatalf("[START-ERR] embedded leaf key missing: %v", err)
	}
	cert, err := tls.X509KeyPair(fullchain, leafKey)
	if err != nil {
		log.Fatalf("[START-ERR] load cert/key failed: %v", err)
	}

	store := newPayloadStore(embeddedPayload, *payloadPath)

	srv := &http.Server{
		Handler: &server{store: store},
		TLSConfig: &tls.Config{
			Certificates: []tls.Certificate{cert},
			NextProtos:   []string{"h2", "http/1.1"},
			MinVersion:   tls.VersionTLS12,
			GetConfigForClient: func(chi *tls.ClientHelloInfo) (*tls.Config, error) {
				sni := strings.TrimSpace(chi.ServerName)
				sni = strings.TrimSuffix(sni, ".")
				sni = strings.ToLower(sni)
				if shouldBlockSNI(sni) {
					log.Printf("[BLOCK-APE] %s sni=%s closed (real-cloud passthrough disabled)", chi.Conn.RemoteAddr(), sni)
					return nil, fmt.Errorf("api-ap sni blocked")
				}
				return nil, nil
			},
		},
		ReadHeaderTimeout: 15 * time.Second,
		IdleTimeout:       300 * time.Second,
		ErrorLog:          log.New(io.Discard, "", 0),
	}

	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatalf("[START-ERR] listen %s failed: %v", *listen, err)
	}
	go func() {
		ch := make(chan os.Signal, 1)
		signal.Notify(ch, syscall.SIGINT, syscall.SIGTERM)
		<-ch
		srv.Close()
	}()

	current := store.get()
	log.Printf("[START] listening %s payload=%dB md5=%s cert=embedded(fullchain.pem)", *listen, len(current), md5Hex(current))
	if err := srv.ServeTLS(ln, "", ""); err != nil {
		log.Fatalf("[START-ERR] serve failed: %v", err)
	}
}
