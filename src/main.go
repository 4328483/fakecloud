// fakecloud_ui: 车机本地假云端控制台（HTTP 127.0.0.1:18888）
package main

import (
	"archive/tar"
	"compress/gzip"
	"context"
	"crypto/md5"
	"crypto/sha256"
	_ "embed"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"time"
)

//go:embed index.html
var indexHTML []byte

const version = "0.1.8"

var (
	listenAddr  = flag.String("listen", "127.0.0.1:18888", "listen address")
	baseDir     = flag.String("base", "/var/wany/fakecloud", "fakecloud install dir")
	runDir      = flag.String("run", "/run/tesla/fakecloud", "runtime dir")
	startScript = flag.String("start-script", "/var/wany/fakecloud/fakecloud_start.sh", "fakecloud_start.sh path")
	uiPort      = flag.Int("ui-port", 18888, "port the UI listens on (shown in status)")
	unixSock    = flag.String("unix", "", "optional unix socket path to also listen on (for chromium netns relay)")
	updateURL   = flag.String("update-manifest", "https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json", "update manifest URL (latest.json)")
	updateMirror = flag.String("update-mirror", "https://cdn.jsdelivr.net/gh/4328483/fakecloud@main/latest.json", "update manifest mirror URL")
)

type statusResp struct {
	OK       bool        `json:"ok"`
	Version  string      `json:"version"`
	Time     string      `json:"time"`
	Service  svcStatus   `json:"service"`
	Hosts    hostsStatus `json:"hosts"`
	CA       caStatus    `json:"ca"`
	Payload  payloadInfo `json:"payload"`
	VarExec  bool        `json:"var_exec"`
	LogPath  string      `json:"log_path"`
	UIPort   int         `json:"ui_port"`
	StartSh  string      `json:"start_script"`
	BasePath string      `json:"base_path"`
	Errors   []string    `json:"errors,omitempty"`
}

type svcStatus struct {
	Running    bool   `json:"running"`
	PID        int    `json:"pid"`
	Listening  bool   `json:"listening"`
	Port       int    `json:"port"`
	PayloadMD5 string `json:"payload_md5"`
}

type hostsStatus struct {
	Mounted bool     `json:"mounted"`
	Mapped  bool     `json:"mapped"`
	Lines   []string `json:"lines"`
}

type caStatus struct {
	Mounted   bool `json:"mounted"`
	CertCount int  `json:"cert_count"`
}

type payloadInfo struct {
	Bytes   int64  `json:"bytes"`
	MD5     string `json:"md5"`
	SHA256  string `json:"sha256"`
	ModTime string `json:"mtime"`
}

type requestHit struct {
	Time   string `json:"time"`
	Tag    string `json:"tag"`
	Method string `json:"method"`
	URL    string `json:"url"`
	Host   string `json:"host"`
	Path   string `json:"path"`
	Status string `json:"status"`
	Size   string `json:"size"`
	Line   string `json:"line"`
}

type hitsResp struct {
	OK       bool        `json:"ok"`
	Hits     int         `json:"hits"`
	Count    int         `json:"count"`
	Latest   *requestHit `json:"latest"`
	LogMtime int64       `json:"log_mtime"`
	LogSize  int64       `json:"log_size"`
}

var hitRe = regexp.MustCompile(`^(\d{4}/\d{2}/\d{2} \d{2}:\d{2}:\d{2}) \[([A-Za-z0-9_]+)\] (\S+) (\S+) (\S+) .*?-> (\d+) (\S+)`)
var reqRe = regexp.MustCompile(`^(\d{4}/\d{2}/\d{2} \d{2}:\d{2}:\d{2}) \[([A-Za-z0-9_]+)\] (\S+) (\S+) (\S+)`)

func parseHits() hitsResp {
	resp := hitsResp{OK: true}
	logPath := filepath.Join(*runDir, "fakecloud_srv.log")
	fi, err := os.Stat(logPath)
	if err != nil {
		return resp
	}
	resp.LogMtime = fi.ModTime().Unix()
	resp.LogSize = fi.Size()
	b, err := os.ReadFile(logPath)
	if err != nil {
		return resp
	}
	for _, line := range strings.Split(string(b), "\n") {
		line = strings.TrimRight(line, "\r")
		// 只统计真正命中 payload 的请求（[HIT]）；[STUB503] 等模拟错误不算命中
		if !strings.Contains(line, " [HIT] ") {
			continue
		}
		var h requestHit
		if m := hitRe.FindStringSubmatch(line); m != nil {
			h.Time, h.Tag, _, h.Method, h.URL, h.Status, h.Size = m[1], m[2], m[3], m[4], m[5], m[6], m[7]
		} else if m := reqRe.FindStringSubmatch(line); m != nil {
			h.Time, h.Tag, _, h.Method, h.URL = m[1], m[2], m[3], m[4], m[5]
		} else {
			continue
		}
		if h.Tag != "HIT" {
			continue
		}
		resp.Count++
		resp.Hits++
		if t, err := time.ParseInLocation("2006/01/02 15:04:05", h.Time, time.Local); err == nil {
			h.Time = toBeijing(t).Format("01-02 15:04:05")
		} else if len(h.Time) >= 19 {
			h.Time = h.Time[11:19]
		}
		if u, err := url.Parse(h.URL); err == nil && u.Host != "" {
			h.Host = strings.TrimSuffix(u.Host, ":443")
			h.Path = h.Host + u.Path
			if u.RawQuery != "" {
				h.Path += "?" + u.RawQuery
			}
		} else {
			h.Path = h.URL
		}
		h.Line = line
		hh := h
		resp.Latest = &hh
	}
	return resp
}

func handleHits(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, 200, parseHits())
}

// 车机系统时区是 America/Los_Angeles（PST），控制台统一转成北京时间（UTC+8）显示
var bjLoc = time.FixedZone("CST", 8*3600)

func toBeijing(t time.Time) time.Time { return t.In(bjLoc) }

var logTimeRe = regexp.MustCompile(`^(\d{4}/\d{2}/\d{2} \d{2}:\d{2}:\d{2}) `)

func convertLogTimes(text string) string {
	lines := strings.Split(text, "\n")
	for i, line := range lines {
		if m := logTimeRe.FindStringSubmatch(line); m != nil {
			if t, err := time.ParseInLocation("2006/01/02 15:04:05", m[1], time.Local); err == nil {
				lines[i] = toBeijing(t).Format("2006/01/02 15:04:05") + line[len(m[0])-1:]
			}
		}
	}
	return strings.Join(lines, "\n")
}

func logf(format string, a ...any) {
	fmt.Fprintf(os.Stderr, "%s %s\n", time.Now().Format("2006/01/02 15:04:05"), fmt.Sprintf(format, a...))
}

func readPID() int {
	b, err := os.ReadFile(filepath.Join(*runDir, "fakecloud_srv.pid"))
	if err != nil {
		return 0
	}
	pid, _ := strconv.Atoi(strings.TrimSpace(string(b)))
	return pid
}

func procAlive(pid int) bool {
	if pid <= 0 {
		return false
	}
	if err := syscall.Kill(pid, 0); err != nil {
		return false
	}
	cmd, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	if err != nil {
		return false
	}
	return strings.Contains(strings.ReplaceAll(string(cmd), "\x00", " "), "fakecloud")
}

func portListening(ip string, port int) bool {
	// /proc/net/tcp: local_address is little-endian hex IP:PORT
	hexIP := strings.ToUpper(strings.Join(strings.Split(reverseIP(ip), "."), ""))
	// reverseIP returns e.g. "7F000001" already in hex form below
	target := fmt.Sprintf("%s:%04X", hexIP, port)
	data, err := os.ReadFile("/proc/net/tcp")
	if err != nil {
		return false
	}
	for _, line := range strings.Split(string(data), "\n")[1:] {
		f := strings.Fields(line)
		if len(f) < 4 {
			continue
		}
		if strings.EqualFold(f[1], target) && f[3] == "0A" {
			return true
		}
	}
	return false
}

// reverseIP converts "127.0.0.1" to "7F000001" (kernel /proc/net/tcp hex order for IPv4)
func reverseIP(ip string) string {
	parts := strings.Split(ip, ".")
	if len(parts) != 4 {
		return "7F000001"
	}
	b := make([]byte, 4)
	for i := 0; i < 4; i++ {
		n, _ := strconv.Atoi(parts[i])
		b[3-i] = byte(n)
	}
	return strings.ToUpper(hex.EncodeToString(b))
}

func mounts() []string {
	data, err := os.ReadFile("/proc/mounts")
	if err != nil {
		return nil
	}
	return strings.Split(string(data), "\n")
}

func mountTargetHas(target, opt string) (mounted, hasOpt bool) {
	for _, line := range mounts() {
		f := strings.Fields(line)
		if len(f) >= 4 && f[1] == target {
			mounted = true
			for _, o := range strings.Split(f[3], ",") {
				if o == opt {
					hasOpt = true
				}
			}
		}
	}
	return
}

// targetMountCount counts how many mount entries sit on target in /proc/mounts.
// Bind mounts of files from tmpfs (/run/tesla/fakecloud/...) show source "tmpfs", so we
// cannot match by source name: /etc/hosts already has 1 tmpfs mount from AllPlay before
// our bind (ours makes it 2), while ca-certificates.crt has none (ours makes it 1).
func targetMountCount(target string) int {
	n := 0
	for _, line := range mounts() {
		f := strings.Fields(line)
		if len(f) >= 4 && f[1] == target {
			n++
		}
	}
	return n
}

// 通过 inode 是否与 /run/tesla/fakecloud 下的源文件相同来判断 bind 挂载，
// 不依赖 /etc/hosts 原本有多少个 tmpfs 挂载（不同车机 AllPlay 配置可能不同）。
func sameAsRunFile(target, runName string) bool {
	t, err := os.Stat(target)
	if err != nil {
		return false
	}
	s, err := os.Stat(filepath.Join(*runDir, runName))
	if err != nil {
		return false
	}
	return os.SameFile(t, s)
}

func hostsMounted() bool { return sameAsRunFile("/etc/hosts", "fakecloud_hosts") }

func caMounted() bool { return sameAsRunFile("/etc/ssl/certs/ca-certificates.crt", "fakecloud_ca.crt") }

func fileDigest(path string) (info payloadInfo, err error) {
	fi, err := os.Stat(path)
	if err != nil {
		return info, err
	}
	info.Bytes = fi.Size()
	info.ModTime = toBeijing(fi.ModTime()).Format("2006-01-02 15:04:05")
	b, err := os.ReadFile(path)
	if err != nil {
		return info, err
	}
	m := md5.Sum(b)
	s := sha256.Sum256(b)
	info.MD5 = hex.EncodeToString(m[:])
	info.SHA256 = hex.EncodeToString(s[:])
	return info, nil
}

func tailFile(path string, n int) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	lines := strings.Split(strings.TrimRight(string(b), "\n"), "\n")
	if len(lines) > n {
		lines = lines[len(lines)-n:]
	}
	return strings.Join(lines, "\n")
}

func buildStatus() statusResp {
	st := statusResp{
		OK:       true,
		Version:  version,
		Time:     time.Now().Format("2006-01-02 15:04:05"),
		UIPort:   *uiPort,
		StartSh:  *startScript,
		BasePath: *baseDir,
		LogPath:  filepath.Join(*runDir, "fakecloud_srv.log"),
	}
	pid := readPID()
	st.Service.PID = pid
	st.Service.Running = procAlive(pid)
	st.Service.Port = 443
	st.Service.Listening = portListening("127.0.0.1", 443)

	pj := filepath.Join(*baseDir, "payload.json")
	if pi, err := fileDigest(pj); err == nil {
		st.Payload = pi
		st.Service.PayloadMD5 = pi.MD5
	} else {
		st.Errors = append(st.Errors, "payload.json: "+err.Error())
	}

	// hosts
	st.Hosts.Mounted = hostsMounted()
	hb, _ := os.ReadFile("/etc/hosts")
	for _, line := range strings.Split(string(hb), "\n") {
		t := strings.TrimSpace(line)
		if strings.Contains(t, "api-prd.vn.cloud.tesla.cn") {
			st.Hosts.Lines = append(st.Hosts.Lines, t)
		}
	}
	st.Hosts.Mapped = false
	for _, l := range st.Hosts.Lines {
		if strings.HasPrefix(l, "127.0.0.1 ") && strings.Contains(l, "api-prd.vn.cloud.tesla.cn") {
			st.Hosts.Mapped = true
		}
	}

	// CA
	caPath := "/etc/ssl/certs/ca-certificates.crt"
	st.CA.Mounted = caMounted()
	if b, err := os.ReadFile(caPath); err == nil {
		st.CA.CertCount = strings.Count(string(b), "BEGIN CERTIFICATE")
	}
	// /var exec?
	_, noexec := mountTargetHas("/var", "noexec")
	st.VarExec = !noexec
	return st
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func runScript(timeout time.Duration) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()
	cmd := exec.CommandContext(ctx, "/bin/sh", *startScript)
	cmd.Env = append(os.Environ(), "FC_UI_CALLER=1")
	out, err := cmd.CombinedOutput()
	if ctx.Err() == context.DeadlineExceeded {
		return string(out) + "\n(timeout)", errors.New("timeout")
	}
	return string(out), err
}

func handleStatus(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, 200, buildStatus())
}

func handlePayload(w http.ResponseWriter, r *http.Request) {
	pj := filepath.Join(*baseDir, "payload.json")
	switch r.Method {
	case http.MethodGet:
		b, err := os.ReadFile(pj)
		if err != nil {
			writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		w.Header().Set("Content-Type", "application/json; charset=utf-8")
		w.Header().Set("Cache-Control", "no-store")
		_, _ = w.Write(b)
	case http.MethodPost:
		body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
		if err != nil {
			writeJSON(w, 400, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		body = []byte(strings.TrimSpace(string(body)))
		if len(body) == 0 || !json.Valid(body) {
			writeJSON(w, 400, map[string]any{"ok": false, "error": "不是合法 JSON"})
			return
		}
		var obj map[string]json.RawMessage
		if err := json.Unmarshal(body, &obj); err != nil || len(obj) == 0 {
			writeJSON(w, 400, map[string]any{"ok": false, "error": "顶层必须是 JSON 对象且不能为空"})
			return
		}
		old, err := os.ReadFile(pj)
		if err != nil {
			writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		if err := os.WriteFile(pj+".bak", old, 0644); err != nil {
			writeJSON(w, 500, map[string]any{"ok": false, "error": "备份失败: " + err.Error()})
			return
		}
		tmp := pj + ".tmp"
		if err := os.WriteFile(tmp, body, 0644); err != nil {
			writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		if err := os.Rename(tmp, pj); err != nil {
			writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
			return
		}
		m := md5.Sum(body)
		writeJSON(w, 200, map[string]any{"ok": true, "bytes": len(body), "md5": hex.EncodeToString(m[:]), "keys": len(obj)})
	default:
		writeJSON(w, 405, map[string]any{"ok": false, "error": "method not allowed"})
	}
}

func handleStart(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]any{"ok": false, "error": "method not allowed"})
		return
	}
	out, err := runScript(30 * time.Second)
	writeJSON(w, 200, map[string]any{"ok": err == nil, "error": errStr(err), "output": out, "status": buildStatus()})
}

func errStr(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

func handleStop(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]any{"ok": false, "error": "method not allowed"})
		return
	}
	var out strings.Builder
	pid := readPID()
	if procAlive(pid) {
		_ = syscall.Kill(pid, syscall.SIGTERM)
		for i := 0; i < 20; i++ {
			time.Sleep(100 * time.Millisecond)
			if !procAlive(pid) {
				break
			}
		}
		if procAlive(pid) {
			_ = syscall.Kill(pid, syscall.SIGKILL)
		}
		fmt.Fprintf(&out, "[ui] killed pid %d\n", pid)
	} else {
		out.WriteString("[ui] fakecloud not running\n")
	}
	targets := []struct {
		path string
		ours bool
	}{
		{"/etc/hosts", hostsMounted()},
		{"/etc/ssl/certs/ca-certificates.crt", caMounted()},
	}
	for _, t := range targets {
		if t.ours {
			cmd := exec.Command("umount", t.path)
			b, err := cmd.CombinedOutput()
			fmt.Fprintf(&out, "[ui] umount %s rc=%v %s\n", t.path, err, strings.TrimSpace(string(b)))
		} else {
			fmt.Fprintf(&out, "[ui] %s not mounted by fakecloud\n", t.path)
		}
	}
	// restore /var noexec if it was remounted exec
	if _, noexec := mountTargetHas("/var", "noexec"); !noexec {
		cmd := exec.Command("mount", "-o", "remount,noexec,nosuid,nodev", "/var")
		_ = cmd.Run()
	}
	if b, err := os.ReadFile(filepath.Join(*runDir, "fakecloud_ui_relay.pid")); err == nil {
		if rp, _ := strconv.Atoi(strings.TrimSpace(string(b))); rp > 0 {
			// relay 保留：页面还要通过它继续访问控制台来点“启动”
			fmt.Fprintf(&out, "[ui] chromium relay kept alive pid %d\n", rp)
		}
	}
	writeJSON(w, 200, map[string]any{"ok": true, "output": out.String(), "status": buildStatus()})
}

func handleLog(w http.ResponseWriter, r *http.Request) {
	n := 40
	if q := r.URL.Query().Get("lines"); q != "" {
		if v, err := strconv.Atoi(q); err == nil && v > 0 && v <= 500 {
			n = v
		}
	}
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write([]byte(convertLogTimes(tailFile(filepath.Join(*runDir, "fakecloud_srv.log"), n))))
}


type updateManifest struct {
	Version     string `json:"version"`
	URL         string `json:"url"`
	SHA256      string `json:"sha256"`
	Size        int64  `json:"size"`
	Notes       string `json:"notes"`
	PublishedAt string `json:"published_at"`
}

type updateResp struct {
	OK          bool   `json:"ok"`
	Current     string `json:"current"`
	Latest      string `json:"latest,omitempty"`
	HasUpdate   bool   `json:"has_update"`
	URL         string `json:"url,omitempty"`
	SHA256      string `json:"sha256,omitempty"`
	Size        int64  `json:"size,omitempty"`
	Notes       string `json:"notes,omitempty"`
	PublishedAt string `json:"published_at,omitempty"`
	Source      string `json:"source,omitempty"`
	Error       string `json:"error,omitempty"`
}

var updateClient = &http.Client{Timeout: 25 * time.Second}

func parseVer(s string) [3]int {
	var out [3]int
	s = strings.TrimPrefix(strings.TrimSpace(s), "v")
	parts := strings.Split(s, ".")
	for i := 0; i < 3 && i < len(parts); i++ {
		n := 0
		for _, c := range parts[i] {
			if c < '0' || c > '9' {
				break
			}
			n = n*10 + int(c-'0')
		}
		out[i] = n
	}
	return out
}

func verLess(a, b string) bool {
	va, vb := parseVer(a), parseVer(b)
	for i := 0; i < 3; i++ {
		if va[i] != vb[i] {
			return va[i] < vb[i]
		}
	}
	return false
}

func fetchManifest() (updateManifest, string, error) {
	var lastErr error
	urls := []string{*updateURL}
	if *updateMirror != "" && *updateMirror != *updateURL {
		urls = append(urls, *updateMirror)
	}
	for _, u := range urls {
		req, err := http.NewRequest(http.MethodGet, u, nil)
		if err != nil {
			lastErr = err
			continue
		}
		req.Header.Set("User-Agent", "fakecloud_ui/"+version)
		resp, err := updateClient.Do(req)
		if err != nil {
			lastErr = err
			continue
		}
		b, err := io.ReadAll(io.LimitReader(resp.Body, 64<<10))
		resp.Body.Close()
		if err != nil {
			lastErr = err
			continue
		}
		if resp.StatusCode != 200 {
			lastErr = fmt.Errorf("%s -> HTTP %d", u, resp.StatusCode)
			continue
		}
		var m updateManifest
		if err := json.Unmarshal(b, &m); err != nil {
			lastErr = err
			continue
		}
		if strings.TrimSpace(m.Version) == "" || strings.TrimSpace(m.URL) == "" {
			lastErr = errors.New("latest.json 缺少 version/url")
			continue
		}
		return m, u, nil
	}
	if lastErr == nil {
		lastErr = errors.New("无法获取更新清单")
	}
	return updateManifest{}, "", lastErr
}

func checkUpdateInternal() updateResp {
	out := updateResp{Current: version}
	m, src, err := fetchManifest()
	if err != nil {
		out.Error = err.Error()
		return out
	}
	out.OK = true
	out.Source = src
	out.Latest = m.Version
	out.HasUpdate = verLess(version, m.Version)
	out.URL = m.URL
	out.SHA256 = m.SHA256
	out.Size = m.Size
	out.Notes = m.Notes
	out.PublishedAt = m.PublishedAt
	return out
}

func handleUpdateCheck(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, 200, checkUpdateInternal())
}

func downloadUpdate(urlStr, dst, wantSHA string) (int64, error) {
	req, err := http.NewRequest(http.MethodGet, urlStr, nil)
	if err != nil {
		return 0, err
	}
	req.Header.Set("User-Agent", "fakecloud_ui/"+version)
	resp, err := updateClient.Do(req)
	if err != nil {
		return 0, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return 0, fmt.Errorf("下载失败 HTTP %d", resp.StatusCode)
	}
	f, err := os.Create(dst)
	if err != nil {
		return 0, err
	}
	h := sha256.New()
	n, err := io.Copy(io.MultiWriter(f, h), io.LimitReader(resp.Body, 200<<20))
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return 0, err
	}
	if n <= 0 {
		return 0, errors.New("下载内容为空")
	}
	got := hex.EncodeToString(h.Sum(nil))
	if wantSHA != "" && !strings.EqualFold(got, strings.TrimSpace(wantSHA)) {
		return 0, fmt.Errorf("sha256 校验失败：期望 %s，实际 %s", wantSHA, got)
	}
	return n, nil
}

func extractTarGz(tarPath, dstDir string) (int, error) {
	f, err := os.Open(tarPath)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	gz, err := gzip.NewReader(f)
	if err != nil {
		return 0, err
	}
	defer gz.Close()
	tr := tar.NewReader(gz)
	n := 0
	for {
		hdr, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			return n, err
		}
		name := filepath.ToSlash(hdr.Name)
		name = strings.TrimPrefix(name, "./")
		name = strings.TrimPrefix(name, "fakecloud/")
		if name == "" || name == "." {
			continue
		}
		clean := filepath.Clean(name)
		if filepath.IsAbs(clean) || clean == ".." || strings.HasPrefix(clean, "../") {
			return n, fmt.Errorf("压缩包内路径非法: %s", hdr.Name)
		}
		target := filepath.Join(dstDir, clean)
		switch hdr.Typeflag {
		case tar.TypeDir:
			if err := os.MkdirAll(target, 0755); err != nil {
				return n, err
			}
		case tar.TypeReg:
			if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
				return n, err
			}
			mode := os.FileMode(0644)
			if hdr.FileInfo().Mode()&0111 != 0 {
				mode = 0755
			}
			out, err := os.OpenFile(target, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, mode)
			if err != nil {
				return n, err
			}
			_, cerr := io.Copy(out, io.LimitReader(tr, 100<<20))
			out.Close()
			if cerr != nil {
				return n, cerr
			}
			_ = os.Chmod(target, mode)
			n++
		}
	}
	return n, nil
}

func copyFileAtomic(src, dst string, mode os.FileMode) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	if err := os.MkdirAll(filepath.Dir(dst), 0755); err != nil {
		return err
	}
	tmp := dst + ".upd"
	out, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, mode)
	if err != nil {
		return err
	}
	_, cerr := io.Copy(out, in)
	if cerr == nil {
		cerr = out.Sync()
	}
	if cerr1 := out.Close(); cerr == nil {
		cerr = cerr1
	}
	if cerr != nil {
		_ = os.Remove(tmp)
		return cerr
	}
	_ = os.Chmod(tmp, mode)
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

func applyUpdateDir(newDir string) (int, error) {
	applied := 0
	err := filepath.Walk(newDir, func(path string, fi os.FileInfo, err error) error {
		if err != nil || fi.IsDir() {
			return err
		}
		rel, err := filepath.Rel(newDir, path)
		if err != nil {
			return err
		}
		rel = filepath.ToSlash(rel)
		// 用户配置 payload.json 不覆盖（新装时若目标不存在才会写入）
		if rel == "payload.json" {
			if _, err := os.Stat(filepath.Join(*baseDir, rel)); err == nil {
				return nil
			}
		}
		mode := os.FileMode(0644)
		switch rel {
		case "fakecloud", "fakecloud_ui", "fakecloud_start.sh", "register_app.sh", "webapp/tesla.fakecloud/config":
			mode = 0755
		}
		if rel == "sha256.txt" {
			return nil
		}
		if err := copyFileAtomic(path, filepath.Join(*baseDir, rel), mode); err != nil {
			return err
		}
		applied++
		return nil
	})
	if err != nil {
		return applied, err
	}
	// 顺带修正旧文件可执行权限（/var noexec 由启动脚本处理）
	for _, f := range []string{"fakecloud", "fakecloud_ui", "fakecloud_start.sh", "register_app.sh"} {
		_ = os.Chmod(filepath.Join(*baseDir, f), 0755)
	}
	return applied, nil
}

func scheduleRestartAfterUpdate(targetVer string) {
	go func() {
		time.Sleep(1200 * time.Millisecond)
		lf, err := os.OpenFile(filepath.Join(*runDir, "fakecloud_update.log"), os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0644)
		if err != nil {
			return
		}
		defer lf.Close()
		fmt.Fprintf(lf, "[update] %s updated to %s, restarting via %s\n", time.Now().Format("2006/01/02 15:04:05"), targetVer, *startScript)
		cmd := exec.Command("/bin/sh", *startScript)
		cmd.Env = append(os.Environ(), "FC_UI_CALLER=1")
		cmd.Stdout = lf
		cmd.Stderr = lf
		_ = cmd.Run()
	}()
}

func handleUpdateApply(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		writeJSON(w, 405, map[string]any{"ok": false, "error": "method not allowed"})
		return
	}
	up := checkUpdateInternal()
	if up.Error != "" {
		writeJSON(w, 500, map[string]any{"ok": false, "error": "检查更新失败: " + up.Error, "current": version})
		return
	}
	force := r.URL.Query().Get("force") == "1"
	if !up.HasUpdate && !force {
		writeJSON(w, 200, map[string]any{"ok": true, "up_to_date": true, "current": version, "latest": up.Latest})
		return
	}
	if err := os.MkdirAll(*runDir, 0755); err != nil {
		writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
		return
	}
	tmpTar := filepath.Join(*runDir, "fakecloud_update.tar.gz")
	tmpDir := filepath.Join(*runDir, "fakecloud_update_new")
	_ = os.RemoveAll(tmpDir)
	_ = os.MkdirAll(tmpDir, 0755)
	size, err := downloadUpdate(up.URL, tmpTar, up.SHA256)
	if err != nil {
		writeJSON(w, 500, map[string]any{"ok": false, "error": err.Error()})
		return
	}
	if _, err := extractTarGz(tmpTar, tmpDir); err != nil {
		writeJSON(w, 500, map[string]any{"ok": false, "error": "解压失败: " + err.Error()})
		return
	}
	for _, req := range []string{"fakecloud", "fakecloud_ui", "fakecloud_start.sh", "register_app.sh", "webapp/tesla.fakecloud/webapp.json"} {
		fi, err := os.Stat(filepath.Join(tmpDir, req))
		if err != nil || fi.IsDir() || fi.Size() == 0 {
			writeJSON(w, 500, map[string]any{"ok": false, "error": "安装包缺少文件: " + req})
			return
		}
	}
	n, err := applyUpdateDir(tmpDir)
	if err != nil {
		writeJSON(w, 500, map[string]any{"ok": false, "error": "写入失败: " + err.Error(), "files": n})
		return
	}
	_ = os.Remove(tmpTar)
	_ = os.RemoveAll(tmpDir)
	scheduleRestartAfterUpdate(up.Latest)
	writeJSON(w, 200, map[string]any{"ok": true, "updated_to": up.Latest, "files": n, "bytes": size, "restarting": true, "message": "已更新 " + strconv.Itoa(n) + " 个文件，控制台即将重启"})
}

func handleIndex(w http.ResponseWriter, r *http.Request) {
	if r.URL.Path != "/" && r.URL.Path != "/index.html" {
		http.NotFound(w, r)
		return
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write(indexHTML)
}

func main() {
	flag.Parse()
	mux := http.NewServeMux()
	mux.HandleFunc("/", handleIndex)
	mux.HandleFunc("/api/status", handleStatus)
	mux.HandleFunc("/api/payload", handlePayload)
	mux.HandleFunc("/api/start", handleStart)
	mux.HandleFunc("/api/restart", handleStart)
	mux.HandleFunc("/api/stop", handleStop)
	mux.HandleFunc("/api/log", handleLog)
	mux.HandleFunc("/api/hits", handleHits)
	mux.HandleFunc("/api/update/check", handleUpdateCheck)
	mux.HandleFunc("/api/update/apply", handleUpdateApply)

	if *unixSock != "" {
		_ = os.Remove(*unixSock)
		ln, err := net.Listen("unix", *unixSock)
		if err != nil {
			logf("unix listen %s: %v", *unixSock, err)
		} else {
			_ = os.Chmod(*unixSock, 0666)
			logf("[fakecloud_ui] unix %s", *unixSock)
			go func() {
				s2 := &http.Server{Handler: mux, ReadHeaderTimeout: 5 * time.Second}
				if err := s2.Serve(ln); err != nil {
					logf("unix serve: %v", err)
				}
			}()
		}
	}
	logf("[fakecloud_ui] %s listening %s base=%s run=%s", version, *listenAddr, *baseDir, *runDir)
	srv := &http.Server{Addr: *listenAddr, Handler: mux, ReadHeaderTimeout: 5 * time.Second}
	if err := srv.ListenAndServe(); err != nil {
		logf("fatal: %v", err)
		os.Exit(1)
	}
}
