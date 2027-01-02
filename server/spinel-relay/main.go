package main

import (
	"bufio"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/pbkdf2"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"
)

const (
	FrameControl byte = 0x01
	FrameRelay   byte = 0x02

	MaxFrameBytes         = 8 * 1024 * 1024
	MaxControlFrameBytes  = 64 * 1024
	maxPendingRelayFrames = 16
	maxPendingRelayBytes  = 256 * 1024
	maxConcurrentConns    = 2048
)

type Account struct {
	Name         string   `json:"name"`
	SaltHex      string   `json:"salt_hex"`
	PasswordHash string   `json:"password_hash"`
	CreatedAt    int64    `json:"created_at"`
	DeviceIDs    []string `json:"device_ids"`
}

type DeviceRecord struct {
	DeviceID        string   `json:"device_id"`
	Account         string   `json:"account"`
	Name            string   `json:"name"`
	PubKeyHex       string   `json:"pub_key_hex"`
	AllowRemote     bool     `json:"allow_remote"`
	AllowHostRemote bool     `json:"allow_host_remote"`
	SandboxRunning  bool     `json:"sandbox_running"`
	LanAddrs        []string `json:"lan_addrs"`
	IPv6Addrs       []string `json:"ipv6_addrs"`
	UdpMapped       string   `json:"udp_mapped"`
	Token           string   `json:"token"`
	LastSeen        int64    `json:"last_seen"`
}

type PairCode struct {
	Code      string `json:"code"`
	Account   string `json:"account"`
	ExpiresAt int64  `json:"expires_at"`
}

type PersistedState struct {
	Accounts map[string]*Account      `json:"accounts"`
	Devices  map[string]*DeviceRecord `json:"devices"`
}

type ClientConn struct {
	mu          sync.Mutex
	conn        net.Conn
	bw          *bufio.Writer
	deviceID    string
	account     string
	relaySid    string
	ephemeral   bool
	isHeartbeat bool
}

func (c *ClientConn) SendControl(v any) error {
	payload, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return c.SendFrame(FrameControl, payload)
}

func (c *ClientConn) SendFrame(ftype byte, payload []byte) error {
	if len(payload) > MaxFrameBytes {
		return fmt.Errorf("frame too large: %d", len(payload))
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	_ = c.conn.SetWriteDeadline(time.Now().Add(15 * time.Second))
	var hdr [5]byte
	hdr[0] = ftype
	binary.BigEndian.PutUint32(hdr[1:5], uint32(len(payload)))
	if _, err := c.bw.Write(hdr[:]); err != nil {
		return err
	}
	if len(payload) > 0 {
		if _, err := c.bw.Write(payload); err != nil {
			return err
		}
	}
	return c.bw.Flush()
}

type pendingRelayFrame struct {
	from    *ClientConn
	payload []byte
}

type RelayPair struct {
	account      string
	a            *ClientConn
	b            *ClientConn
	createdAt    time.Time
	pending      []pendingRelayFrame
	pendingBytes int
}

type rateLimiter struct {
	mu      sync.Mutex
	buckets map[string][]time.Time
}

func (rl *rateLimiter) pruneLocked(key string, cutoff time.Time) []time.Time {
	prev := rl.buckets[key]
	kept := prev[:0]
	for _, ts := range prev {
		if ts.After(cutoff) {
			kept = append(kept, ts)
		}
	}
	if len(kept) == 0 {
		delete(rl.buckets, key)
		return nil
	}
	rl.buckets[key] = kept
	return kept
}

func (rl *rateLimiter) allow(key string, limit int, window time.Duration) bool {
	if limit <= 0 {
		return true
	}
	now := time.Now()
	cutoff := now.Add(-window)
	rl.mu.Lock()
	defer rl.mu.Unlock()
	if rl.buckets == nil {
		rl.buckets = make(map[string][]time.Time)
	}
	if len(rl.buckets) > 4096 {
		for k, times := range rl.buckets {
			if len(times) == 0 || times[len(times)-1].Before(cutoff) {
				delete(rl.buckets, k)
			}
		}
	}
	kept := rl.pruneLocked(key, cutoff)
	if len(kept) >= limit {
		return false
	}
	rl.buckets[key] = append(kept, now)
	return true
}

func (rl *rateLimiter) exceeded(key string, limit int, window time.Duration) bool {
	if limit <= 0 {
		return false
	}
	cutoff := time.Now().Add(-window)
	rl.mu.Lock()
	defer rl.mu.Unlock()
	if rl.buckets == nil {
		return false
	}
	return len(rl.pruneLocked(key, cutoff)) >= limit
}

func (rl *rateLimiter) record(key string, window time.Duration) {
	now := time.Now()
	cutoff := now.Add(-window)
	rl.mu.Lock()
	defer rl.mu.Unlock()
	if rl.buckets == nil {
		rl.buckets = make(map[string][]time.Time)
	}
	kept := rl.pruneLocked(key, cutoff)
	rl.buckets[key] = append(kept, now)
}

func remoteIPString(addr net.Addr) string {
	if addr == nil {
		return "unknown"
	}
	raw := addr.String()
	if host, _, err := net.SplitHostPort(raw); err == nil && host != "" {
		return host
	}
	return raw
}

type RelayServer struct {
	mu            sync.RWMutex
	dataDir       string
	otaDir        string
	otaPublic     bool
	allowRegister bool
	httpHandler   http.Handler
	accounts      map[string]*Account
	devices       map[string]*DeviceRecord
	pairCodes     map[string]*PairCode
	online        map[string]*ClientConn
	tunnels       map[string]*RelayPair
	punchWaiters  map[string]*ClientConn
	limiter       rateLimiter
}

func NewRelayServer(dataDir string) (*RelayServer, error) {
	if err := os.MkdirAll(dataDir, 0700); err != nil {
		return nil, err
	}
	s := &RelayServer{
		dataDir:       dataDir,
		allowRegister: true,
		accounts:      make(map[string]*Account),
		devices:       make(map[string]*DeviceRecord),
		pairCodes:     make(map[string]*PairCode),
		online:        make(map[string]*ClientConn),
		tunnels:       make(map[string]*RelayPair),
		punchWaiters:  make(map[string]*ClientConn),
	}
	_ = s.loadState()
	return s, nil
}

func (s *RelayServer) authorizeOTARequest(r *http.Request) bool {
	if s.otaPublic {
		return true
	}
	devID := strings.TrimSpace(r.Header.Get("X-Spinel-Device-ID"))
	devTok := strings.TrimSpace(r.Header.Get("X-Spinel-Token"))
	if devID != "" && devTok != "" {
		s.mu.RLock()
		d := s.devices[devID]
		ok := d != nil && subtle.ConstantTimeCompare([]byte(d.Token), []byte(devTok)) == 1
		s.mu.RUnlock()
		if ok {
			return true
		}
	}
	if auth := strings.TrimSpace(r.Header.Get("Authorization")); strings.HasPrefix(auth, "Basic ") {
		raw, err := base64.StdEncoding.DecodeString(strings.TrimSpace(strings.TrimPrefix(auth, "Basic ")))
		if err == nil {
			parts := strings.SplitN(string(raw), ":", 2)
			if len(parts) == 2 && parts[0] != "" && parts[1] != "" {
				s.mu.Lock()
				acc := s.accounts[parts[0]]
				ok := false
				if acc != nil {
					var upgrade bool
					ok, upgrade = verifyPassword(parts[1], acc.SaltHex, acc.PasswordHash)
					if ok && upgrade {
						acc.PasswordHash = hashPassword(parts[1], acc.SaltHex)
						_ = s.saveStateLocked()
					}
				}
				s.mu.Unlock()
				if ok {
					return true
				}
			}
		}
	}
	return false
}

// SetOTADir configures the static OTA bundle directory served at https://<host>:7443/ota/.
func (s *RelayServer) SetOTADir(dir string, publicAccess bool) error {
	if dir == "" {
		return nil
	}
	absDir, err := filepath.Abs(dir)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(absDir, 0755); err != nil {
		return err
	}
	s.otaDir = absDir
	s.otaPublic = publicAccess

	mux := http.NewServeMux()
	mux.HandleFunc("/ota/health", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet && r.Method != http.MethodHead {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		w.Header().Set("Cache-Control", "no-store")
		_, _ = fmt.Fprintf(w, "{\"ok\":true,\"auth_required\":%v}\n", !s.otaPublic)
	})
	mux.HandleFunc("/ota/", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet && r.Method != http.MethodHead {
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		clientIP := r.RemoteAddr
		if host, _, err := net.SplitHostPort(clientIP); err == nil && host != "" {
			clientIP = host
		}
		if s.limiter.exceeded("ota_fail:"+clientIP, 20, 5*time.Minute) {
			http.Error(w, "too many authentication failures", http.StatusTooManyRequests)
			return
		}
		if !s.authorizeOTARequest(r) {
			s.limiter.record("ota_fail:"+clientIP, 5*time.Minute)
			w.Header().Set("WWW-Authenticate", `Basic realm="SpinelOS OTA"`)
			http.Error(w, "authentication required", http.StatusUnauthorized)
			return
		}
		rel := strings.TrimPrefix(r.URL.Path, "/ota/")
		if rel == "" || strings.Contains(rel, "..") || strings.Contains(rel, "\\") {
			http.NotFound(w, r)
			return
		}
		cleanRel := filepath.Clean(filepath.FromSlash(rel))
		if cleanRel == "." || filepath.IsAbs(cleanRel) || strings.HasPrefix(cleanRel, "..") {
			http.NotFound(w, r)
			return
		}
		fullPath := filepath.Join(absDir, cleanRel)
		info, err := os.Stat(fullPath)
		if err != nil || info.IsDir() {
			http.NotFound(w, r)
			return
		}
		if strings.HasSuffix(cleanRel, ".json") || strings.HasSuffix(cleanRel, ".sig") || strings.HasSuffix(cleanRel, ".sh") {
			w.Header().Set("Cache-Control", "no-store")
		} else {
			w.Header().Set("Cache-Control", "public, max-age=86400")
		}
		http.ServeFile(w, r, fullPath)
	})
	s.httpHandler = mux
	return nil
}

func (s *RelayServer) statePath() string {
	return filepath.Join(s.dataDir, "state.json")
}

func (s *RelayServer) loadState() error {
	b, err := os.ReadFile(s.statePath())
	if err != nil {
		return err
	}
	var st PersistedState
	if err := json.Unmarshal(b, &st); err != nil {
		return err
	}
	if st.Accounts != nil {
		s.accounts = st.Accounts
	}
	if st.Devices != nil {
		s.devices = st.Devices
	}
	return nil
}

func (s *RelayServer) saveStateLocked() error {
	st := PersistedState{
		Accounts: s.accounts,
		Devices:  s.devices,
	}
	b, err := json.MarshalIndent(st, "", "  ")
	if err != nil {
		return err
	}
	tmp := s.statePath() + ".tmp"
	if err := os.WriteFile(tmp, b, 0600); err != nil {
		return err
	}
	return os.Rename(tmp, s.statePath())
}

const (
	pbkdf2Prefix = "pbkdf2-sha256$"
	pbkdf2Iter   = 210000
)

func legacyHashPassword(password, saltHex string) string {
	h := sha256.New()
	h.Write([]byte("spinel-relay-v1:"))
	h.Write([]byte(saltHex))
	h.Write([]byte(":"))
	h.Write([]byte(password))
	sum := h.Sum(nil)
	for i := 0; i < 4096; i++ {
		h.Reset()
		h.Write(sum)
		sum = h.Sum(nil)
	}
	return hex.EncodeToString(sum)
}

func hashPassword(password, saltHex string) string {
	dk, err := pbkdf2.Key(sha256.New, password, []byte(saltHex), pbkdf2Iter, 32)
	if err != nil {
		return legacyHashPassword(password, saltHex)
	}
	return fmt.Sprintf("%s%d$%s", pbkdf2Prefix, pbkdf2Iter, hex.EncodeToString(dk))
}

func verifyPassword(password, saltHex, stored string) (ok bool, needsUpgrade bool) {
	if strings.HasPrefix(stored, pbkdf2Prefix) {
		rest := strings.TrimPrefix(stored, pbkdf2Prefix)
		parts := strings.SplitN(rest, "$", 2)
		if len(parts) != 2 {
			return false, false
		}
		iter, err := strconv.Atoi(parts[0])
		if err != nil || iter < 10000 || iter > 2000000 {
			return false, false
		}
		dk, err := pbkdf2.Key(sha256.New, password, []byte(saltHex), iter, 32)
		if err != nil {
			return false, false
		}
		got := hex.EncodeToString(dk)
		if subtle.ConstantTimeCompare([]byte(got), []byte(parts[1])) == 1 {
			return true, iter < pbkdf2Iter
		}
		return false, false
	}
	want := legacyHashPassword(password, saltHex)
	if subtle.ConstantTimeCompare([]byte(want), []byte(stored)) == 1 {
		return true, true
	}
	return false, false
}

func (s *RelayServer) pruneExpiredPairCodesLocked(now int64) {
	for code, pc := range s.pairCodes {
		if pc == nil || now > pc.ExpiresAt {
			delete(s.pairCodes, code)
		}
	}
}

func randomHex(nBytes int) string {
	b := make([]byte, nBytes)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}

func randomDigits(n int) string {
	out := make([]byte, n)
	for i := 0; i < n; i++ {
		v, err := rand.Int(rand.Reader, big.NewInt(10))
		if err != nil {
			out[i] = '0'
		} else {
			out[i] = byte('0' + v.Int64())
		}
	}
	return string(out)
}

type ControlMsg struct {
	Type           string   `json:"type"`
	ReqID          string   `json:"req_id,omitempty"`
	Account        string   `json:"account,omitempty"`
	Password       string   `json:"password,omitempty"`
	Token          string   `json:"token,omitempty"`
	PairCode       string   `json:"pair_code,omitempty"`
	DeviceID       string   `json:"device_id,omitempty"`
	DeviceName     string   `json:"device_name,omitempty"`
	PubKeyHex       string   `json:"pub_key_hex,omitempty"`
	AllowRemote     bool     `json:"allow_remote,omitempty"`
	AllowHostRemote bool     `json:"allow_host_remote,omitempty"`
	SandboxRunning  bool     `json:"sandbox_running,omitempty"`
	LanAddrs       []string `json:"lan_addrs,omitempty"`
	IPv6Addrs      []string `json:"ipv6_addrs,omitempty"`
	UdpMapped      string   `json:"udp_mapped,omitempty"`
	TargetDeviceID string   `json:"target_device_id,omitempty"`
	SessionID      string   `json:"session_id,omitempty"`
	Candidates     []string `json:"candidates,omitempty"`
	EphemeralPub   string   `json:"ephemeral_pub,omitempty"`
	Signature      string   `json:"signature,omitempty"`
	Ephemeral      bool     `json:"ephemeral,omitempty"`
	Role           string   `json:"role,omitempty"`
}

func readFrame(r *bufio.Reader, allowRelayMedia bool) (byte, []byte, error) {
	var hdr [5]byte
	if _, err := io.ReadFull(r, hdr[:]); err != nil {
		return 0, nil, err
	}
	ftype := hdr[0]
	sz := binary.BigEndian.Uint32(hdr[1:5])
	limit := uint32(MaxControlFrameBytes)
	if ftype == FrameRelay {
		if !allowRelayMedia {
			return 0, nil, fmt.Errorf("relay media frame before relay_join")
		}
		limit = MaxFrameBytes
	}
	if sz > limit {
		return 0, nil, fmt.Errorf("oversized frame: %d (limit %d)", sz, limit)
	}
	buf := make([]byte, sz)
	if sz > 0 {
		if _, err := io.ReadFull(r, buf); err != nil {
			return 0, nil, err
		}
	}
	return ftype, buf, nil
}

type peekedConn struct {
	net.Conn
	br *bufio.Reader
}

func (p *peekedConn) Read(b []byte) (int, error) {
	return p.br.Read(b)
}

type singleConnListener struct {
	mu   sync.Mutex
	conn net.Conn
	addr net.Addr
}

func (l *singleConnListener) Accept() (net.Conn, error) {
	l.mu.Lock()
	c := l.conn
	l.conn = nil
	l.mu.Unlock()
	if c == nil {
		return nil, net.ErrClosed
	}
	return c, nil
}

func (l *singleConnListener) Close() error   { return nil }
func (l *singleConnListener) Addr() net.Addr { return l.addr }

func serveSingleHTTPConn(conn net.Conn, br *bufio.Reader, handler http.Handler) {
	done := make(chan struct{})
	var closeOnce sync.Once
	markDone := func() {
		closeOnce.Do(func() { close(done) })
	}
	srv := &http.Server{
		Handler:           handler,
		ReadHeaderTimeout: 10 * time.Second,
		WriteTimeout:      180 * time.Second,
		IdleTimeout:       30 * time.Second,
		ConnState: func(_ net.Conn, st http.ConnState) {
			if st == http.StateClosed || st == http.StateHijacked {
				markDone()
			}
		},
	}
	ln := &singleConnListener{
		conn: &peekedConn{Conn: conn, br: br},
		addr: conn.LocalAddr(),
	}
	_ = srv.Serve(ln)
	<-done
}

func (s *RelayServer) handleConn(conn net.Conn) {
	br := bufio.NewReaderSize(conn, 64*1024)
	_ = conn.SetReadDeadline(time.Now().Add(15 * time.Second))
	first, err := br.Peek(1)
	if err != nil {
		_ = conn.Close()
		return
	}
	_ = conn.SetReadDeadline(time.Time{})

	// Non-binary connections (ASCII HTTP requests such as GET/HEAD) serve the static /ota endpoint.
	if first[0] != FrameControl && first[0] != FrameRelay {
		if s.httpHandler != nil {
			serveSingleHTTPConn(conn, br, s.httpHandler)
		} else {
			_ = conn.Close()
		}
		return
	}

	cc := &ClientConn{
		conn: conn,
		bw:   bufio.NewWriterSize(conn, 64*1024),
	}
	defer func() {
		s.cleanupConn(cc)
		_ = conn.Close()
	}()

	for {
		if cc.account == "" && cc.relaySid == "" {
			_ = conn.SetReadDeadline(time.Now().Add(15 * time.Second))
		} else {
			_ = conn.SetReadDeadline(time.Now().Add(90 * time.Second))
		}
		ftype, payload, err := readFrame(br, cc.relaySid != "")
		if err != nil {
			return
		}
		if ftype == FrameRelay {
			s.forwardRelayPayload(cc, payload)
			continue
		}
		if ftype != FrameControl {
			return
		}
		var msg ControlMsg
		if err := json.Unmarshal(payload, &msg); err != nil {
			_ = cc.SendControl(map[string]any{"type": "error", "error": "invalid json"})
			continue
		}
		s.handleControl(cc, &msg)
	}
}

func (s *RelayServer) forwardRelayPayload(cc *ClientConn, payload []byte) {
	if len(payload) < 16 {
		return
	}
	sid := hex.EncodeToString(payload[:16])
	s.mu.Lock()
	pair := s.tunnels[sid]
	var peer *ClientConn
	if pair != nil {
		if pair.a == cc {
			peer = pair.b
		} else if pair.b == cc {
			peer = pair.a
		}
		if peer == nil && (pair.a == cc || pair.b == cc) {
			if len(pair.pending) < maxPendingRelayFrames && pair.pendingBytes+len(payload) <= maxPendingRelayBytes {
				cp := append([]byte(nil), payload...)
				pair.pending = append(pair.pending, pendingRelayFrame{from: cc, payload: cp})
				pair.pendingBytes += len(cp)
			}
		}
	}
	s.mu.Unlock()
	if peer != nil {
		_ = peer.SendFrame(FrameRelay, payload)
	}
}

func (s *RelayServer) cleanupConn(cc *ClientConn) {
	var peerToClose *ClientConn
	s.mu.Lock()
	if cc.deviceID != "" && s.online[cc.deviceID] == cc {
		delete(s.online, cc.deviceID)
	}
	for sid, waiter := range s.punchWaiters {
		if waiter == cc {
			delete(s.punchWaiters, sid)
		}
	}
	if cc.relaySid != "" {
		if p, ok := s.tunnels[cc.relaySid]; ok {
			if p.a == cc {
				p.a = nil
				if p.b != nil {
					peerToClose = p.b
				}
			} else if p.b == cc {
				p.b = nil
				if p.a != nil {
					peerToClose = p.a
				}
			}
			if len(p.pending) > 0 {
				kept := p.pending[:0]
				keptBytes := 0
				for _, pf := range p.pending {
					if pf.from != cc {
						kept = append(kept, pf)
						keptBytes += len(pf.payload)
					}
				}
				p.pending = kept
				p.pendingBytes = keptBytes
			}
			if peerToClose != nil || (p.a == nil && p.b == nil) {
				delete(s.tunnels, cc.relaySid)
			}
		}
	}
	s.mu.Unlock()
	if peerToClose != nil {
		_ = peerToClose.conn.Close()
	}
}

func (s *RelayServer) sendResp(cc *ClientConn, reqID string, ok bool, errMsg string, extra map[string]any) {
	m := map[string]any{
		"type":   "resp",
		"req_id": reqID,
		"ok":     ok,
	}
	if errMsg != "" {
		m["error"] = errMsg
	}
	for k, v := range extra {
		m[k] = v
	}
	_ = cc.SendControl(m)
}

func (s *RelayServer) deviceListLocked(account string) []map[string]any {
	acc := s.accounts[account]
	if acc == nil {
		return nil
	}
	out := make([]map[string]any, 0, len(acc.DeviceIDs))
	for _, did := range acc.DeviceIDs {
		d := s.devices[did]
		if d == nil {
			continue
		}
		_, isOnline := s.online[did]
		out = append(out, map[string]any{
			"device_id":         d.DeviceID,
			"name":              d.Name,
			"pub_key_hex":       d.PubKeyHex,
			"online":            isOnline,
			"allow_remote":      d.AllowRemote,
			"allow_host_remote": d.AllowHostRemote,
			"sandbox_running":   d.SandboxRunning,
			"lan_addrs":       d.LanAddrs,
			"ipv6_addrs":      d.IPv6Addrs,
			"udp_mapped":      d.UdpMapped,
			"last_seen":       d.LastSeen,
		})
	}
	return out
}

func (s *RelayServer) bindDeviceLocked(cc *ClientConn, account string, msg *ControlMsg, issueToken bool) string {
	acc := s.accounts[account]
	d := s.devices[msg.DeviceID]
	if d == nil {
		d = &DeviceRecord{
			DeviceID: msg.DeviceID,
			Account:  account,
		}
		s.devices[msg.DeviceID] = d
		acc.DeviceIDs = append(acc.DeviceIDs, msg.DeviceID)
	}
	if d.Account != account {
		return ""
	}
	if msg.DeviceName != "" {
		d.Name = msg.DeviceName
	}
	if msg.PubKeyHex != "" {
		d.PubKeyHex = msg.PubKeyHex
	}
	d.AllowRemote = msg.AllowRemote
	d.AllowHostRemote = msg.AllowHostRemote
	d.SandboxRunning = msg.SandboxRunning
	d.LanAddrs = msg.LanAddrs
	d.IPv6Addrs = msg.IPv6Addrs
	if msg.UdpMapped != "" {
		d.UdpMapped = msg.UdpMapped
	}
	d.LastSeen = time.Now().Unix()
	if issueToken || d.Token == "" {
		d.Token = randomHex(24)
	}
	if cc.deviceID == msg.DeviceID || cc.deviceID == "" {
		cc.deviceID = msg.DeviceID
		cc.account = account
		cc.ephemeral = msg.Ephemeral
		if !msg.Ephemeral {
			existing := s.online[msg.DeviceID]
			if existing == nil || existing == cc || !existing.isHeartbeat || msg.Role == "hostd" {
				s.online[msg.DeviceID] = cc
			}
		}
	}
	_ = s.saveStateLocked()
	return d.Token
}

func (s *RelayServer) handleControl(cc *ClientConn, msg *ControlMsg) {
	clientIP := remoteIPString(cc.conn.RemoteAddr())
	switch msg.Type {
	case "register":
		if !s.allowRegister {
			s.sendResp(cc, msg.ReqID, false, "服务端已关闭新账号注册，请通过已有设备生成 6 位配对码加入", nil)
			return
		}
		if !s.limiter.allow("reg:"+clientIP, 5, 10*time.Minute) {
			s.sendResp(cc, msg.ReqID, false, "注册请求过于频繁，请稍后再试", nil)
			return
		}
		if msg.Account == "" || len(msg.Password) < 6 || msg.DeviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "账号、密码(至少6位)与设备ID不能为空", nil)
			return
		}
		s.mu.RLock()
		exists := s.accounts[msg.Account] != nil
		s.mu.RUnlock()
		if exists {
			s.sendResp(cc, msg.ReqID, false, "该 Spinel ID 已存在，请直接登录", nil)
			return
		}
		// Compute PBKDF2 outside the global server mutex so logins/heartbeats stay responsive.
		salt := randomHex(16)
		pwHash := hashPassword(msg.Password, salt)
		s.mu.Lock()
		if s.accounts[msg.Account] != nil {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "该 Spinel ID 已存在，请直接登录", nil)
			return
		}
		s.accounts[msg.Account] = &Account{
			Name:         msg.Account,
			SaltHex:      salt,
			PasswordHash: pwHash,
			CreatedAt:    time.Now().Unix(),
		}
		tok := s.bindDeviceLocked(cc, msg.Account, msg, true)
		devs := s.deviceListLocked(msg.Account)
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"account": msg.Account, "token": tok, "devices": devs})

	case "login":
		if msg.Account == "" || msg.DeviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "账号与设备 ID 不能为空", nil)
			return
		}
		if s.limiter.exceeded("auth_fail:"+clientIP, 15, 5*time.Minute) {
			s.sendResp(cc, msg.ReqID, false, "登录失败次数过多，请 5 分钟后再试", nil)
			return
		}
		s.mu.RLock()
		acc := s.accounts[msg.Account]
		var accSalt, accHash, devToken, devAccount string
		if acc != nil {
			accSalt = acc.SaltHex
			accHash = acc.PasswordHash
		}
		if existing := s.devices[msg.DeviceID]; existing != nil {
			devToken = existing.Token
			devAccount = existing.Account
		}
		s.mu.RUnlock()
		if acc == nil {
			s.limiter.record("auth_fail:"+clientIP, 5*time.Minute)
			s.sendResp(cc, msg.ReqID, false, "账号不存在，请先注册", nil)
			return
		}
		authOK := false
		var upgradedHash string
		if msg.Token != "" {
			if devToken != "" && devAccount == msg.Account {
				authOK = subtle.ConstantTimeCompare([]byte(devToken), []byte(msg.Token)) == 1
			}
		} else if msg.Password != "" {
			var upgrade bool
			authOK, upgrade = verifyPassword(msg.Password, accSalt, accHash)
			if authOK && upgrade {
				upgradedHash = hashPassword(msg.Password, accSalt)
			}
		}
		if !authOK {
			s.limiter.record("auth_fail:"+clientIP, 5*time.Minute)
			s.sendResp(cc, msg.ReqID, false, "账号或密码/凭证无效", nil)
			return
		}
		s.mu.Lock()
		accNow := s.accounts[msg.Account]
		if accNow == nil {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "账号不存在，请先注册", nil)
			return
		}
		if upgradedHash != "" && accNow.SaltHex == accSalt {
			accNow.PasswordHash = upgradedHash
		}
		if existing := s.devices[msg.DeviceID]; existing != nil && existing.Account != msg.Account {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "设备已绑定其他账号", nil)
			return
		}
		tok := s.bindDeviceLocked(cc, msg.Account, msg, msg.Password != "")
		devs := s.deviceListLocked(msg.Account)
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"account": msg.Account, "token": tok, "devices": devs})

	case "pair_create":
		if cc.account == "" {
			s.sendResp(cc, msg.ReqID, false, "请先登录 Spinel ID", nil)
			return
		}
		now := time.Now().Unix()
		s.mu.Lock()
		s.pruneExpiredPairCodesLocked(now)
		activeForAcc := 0
		for _, pc := range s.pairCodes {
			if pc != nil && pc.Account == cc.account {
				activeForAcc++
			}
		}
		if activeForAcc >= 5 {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "当前账号未过期的配对码过多，请稍后再生成", nil)
			return
		}
		code := randomDigits(6)
		exp := time.Now().Add(5 * time.Minute).Unix()
		s.pairCodes[code] = &PairCode{Code: code, Account: cc.account, ExpiresAt: exp}
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"pair_code": code, "expires_at": exp})

	case "pair_claim":
		if !s.limiter.allow("pair:"+clientIP, 6, 5*time.Minute) || !s.limiter.allow("pair:global", 30, 5*time.Minute) {
			s.sendResp(cc, msg.ReqID, false, "配对尝试过于频繁，请 5 分钟后再试", nil)
			return
		}
		if msg.PairCode == "" || msg.DeviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "配对码和设备 ID 不能为空", nil)
			return
		}
		now := time.Now().Unix()
		s.mu.Lock()
		s.pruneExpiredPairCodesLocked(now)
		pc := s.pairCodes[msg.PairCode]
		if pc == nil || now > pc.ExpiresAt {
			delete(s.pairCodes, msg.PairCode)
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "配对码无效或已过期", nil)
			return
		}
		account := pc.Account
		delete(s.pairCodes, msg.PairCode)
		if existing := s.devices[msg.DeviceID]; existing != nil && existing.Account != account {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "该设备已绑定其他账号", nil)
			return
		}
		tok := s.bindDeviceLocked(cc, account, msg, true)
		devs := s.deviceListLocked(account)
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"account": account, "token": tok, "devices": devs})

	case "heartbeat":
		if cc.account == "" || cc.deviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "未认证连接", nil)
			return
		}
		s.mu.Lock()
		cc.ephemeral = false
		cc.isHeartbeat = true
		s.online[cc.deviceID] = cc
		d := s.devices[cc.deviceID]
		if d != nil {
			if msg.DeviceName != "" {
				d.Name = msg.DeviceName
			}
			d.AllowRemote = msg.AllowRemote
			d.AllowHostRemote = msg.AllowHostRemote
			d.SandboxRunning = msg.SandboxRunning
			d.LanAddrs = msg.LanAddrs
			d.IPv6Addrs = msg.IPv6Addrs
			if msg.UdpMapped != "" {
				d.UdpMapped = msg.UdpMapped
			}
			d.LastSeen = time.Now().Unix()
		}
		devs := s.deviceListLocked(cc.account)
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"devices": devs})

	case "device_list":
		if cc.account == "" {
			s.sendResp(cc, msg.ReqID, false, "未登录", nil)
			return
		}
		s.mu.RLock()
		devs := s.deviceListLocked(cc.account)
		s.mu.RUnlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"devices": devs})

	case "device_remove":
		if cc.account == "" || msg.TargetDeviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "参数缺失", nil)
			return
		}
		s.mu.Lock()
		d := s.devices[msg.TargetDeviceID]
		if d == nil || d.Account != cc.account {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "设备不存在或无权操作", nil)
			return
		}
		delete(s.devices, msg.TargetDeviceID)
		if acc := s.accounts[cc.account]; acc != nil {
			filtered := acc.DeviceIDs[:0]
			for _, id := range acc.DeviceIDs {
				if id != msg.TargetDeviceID {
					filtered = append(filtered, id)
				}
			}
			acc.DeviceIDs = filtered
		}
		if peer := s.online[msg.TargetDeviceID]; peer != nil {
			delete(s.online, msg.TargetDeviceID)
			_ = peer.conn.Close()
		}
		_ = s.saveStateLocked()
		devs := s.deviceListLocked(cc.account)
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"devices": devs})

	case "punch_offer", "punch_answer":
		if cc.account == "" || msg.TargetDeviceID == "" {
			s.sendResp(cc, msg.ReqID, false, "未登录或目标设备为空", nil)
			return
		}
		s.mu.Lock()
		target := s.devices[msg.TargetDeviceID]
		var peerConn *ClientConn
		if msg.Type == "punch_answer" && msg.SessionID != "" {
			if w := s.punchWaiters[msg.SessionID]; w != nil && w.account == cc.account {
				peerConn = w
				delete(s.punchWaiters, msg.SessionID)
			}
		}
		if peerConn == nil {
			peerConn = s.online[msg.TargetDeviceID]
		}
		if target == nil || target.Account != cc.account || peerConn == nil {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "目标设备当前不在线", nil)
			return
		}
		if msg.Type == "punch_offer" && msg.SessionID != "" {
			s.punchWaiters[msg.SessionID] = cc
		}
		s.mu.Unlock()
		fwd := map[string]any{
			"type":           msg.Type,
			"from_device_id": cc.deviceID,
			"from_pub_hex":   s.getDevicePubKey(cc.deviceID),
			"session_id":     msg.SessionID,
			"candidates":     msg.Candidates,
			"ephemeral_pub":  msg.EphemeralPub,
			"signature":      msg.Signature,
		}
		if err := peerConn.SendControl(fwd); err != nil {
			s.sendResp(cc, msg.ReqID, false, "转发信令失败", nil)
			return
		}
		s.sendResp(cc, msg.ReqID, true, "", nil)

	case "relay_join":
		// Authenticates a secondary or primary TLS stream into a relay tunnel identified by 32-hex SessionID.
		if len(msg.SessionID) != 32 || msg.DeviceID == "" || msg.Token == "" {
			s.sendResp(cc, msg.ReqID, false, "无效中继会话参数", nil)
			return
		}
		s.mu.Lock()
		d := s.devices[msg.DeviceID]
		if d == nil || subtle.ConstantTimeCompare([]byte(d.Token), []byte(msg.Token)) != 1 {
			s.mu.Unlock()
			s.sendResp(cc, msg.ReqID, false, "中继设备凭证无效", nil)
			return
		}
		if msg.TargetDeviceID != "" {
			td := s.devices[msg.TargetDeviceID]
			if td == nil || td.Account != d.Account {
				s.mu.Unlock()
				s.sendResp(cc, msg.ReqID, false, "目标设备不属于同一账号", nil)
				return
			}
		}
		if cc.relaySid != "" && cc.relaySid != msg.SessionID {
			// Detach from prior tunnel before joining a new one to prevent leaking s.tunnels entries.
			if old, ok := s.tunnels[cc.relaySid]; ok {
				if old.a == cc {
					old.a = nil
				}
				if old.b == cc {
					old.b = nil
				}
				if old.a == nil && old.b == nil {
					delete(s.tunnels, cc.relaySid)
				}
			}
			cc.relaySid = ""
		}
		pair := s.tunnels[msg.SessionID]
		if pair == nil {
			pair = &RelayPair{account: d.Account, a: cc, createdAt: time.Now()}
			s.tunnels[msg.SessionID] = pair
		} else {
			if pair.account != "" && pair.account != d.Account {
				s.mu.Unlock()
				s.sendResp(cc, msg.ReqID, false, "无权加入其他账号的中继隧道", nil)
				return
			}
			if pair.a == cc || pair.b == cc {
				// Idempotent rejoin by an existing tunnel participant.
			} else if pair.a == nil {
				pair.a = cc
			} else if pair.b == nil {
				pair.b = cc
			} else {
				s.mu.Unlock()
				s.sendResp(cc, msg.ReqID, false, "中继隧道已满", nil)
				return
			}
		}
		cc.deviceID = d.DeviceID
		cc.account = d.Account
		cc.relaySid = msg.SessionID
		paired := (pair.a != nil && pair.b != nil)
		var flushFrames [][]byte
		if paired && len(pair.pending) > 0 {
			for _, pf := range pair.pending {
				if pf.from != cc {
					flushFrames = append(flushFrames, pf.payload)
				}
			}
			pair.pending = nil
			pair.pendingBytes = 0
		}
		s.mu.Unlock()
		s.sendResp(cc, msg.ReqID, true, "", map[string]any{"paired": paired})
		for _, pl := range flushFrames {
			_ = cc.SendFrame(FrameRelay, pl)
		}

	default:
		s.sendResp(cc, msg.ReqID, false, "unknown command: "+msg.Type, nil)
	}
}

func (s *RelayServer) getDevicePubKey(did string) string {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if d := s.devices[did]; d != nil {
		return d.PubKeyHex
	}
	return ""
}

func ensureTLSCert(certPath, keyPath string) (tls.Certificate, string, error) {
	if _, err := os.Stat(certPath); err == nil {
		if _, err2 := os.Stat(keyPath); err2 == nil {
			cert, loadErr := tls.LoadX509KeyPair(certPath, keyPath)
			if loadErr == nil && len(cert.Certificate) > 0 {
				fp := sha256.Sum256(cert.Certificate[0])
				return cert, "sha256-" + hex.EncodeToString(fp[:]), nil
			}
		}
	}

	priv, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 62))
	if err != nil {
		return tls.Certificate{}, "", err
	}
	tmpl := x509.Certificate{
		SerialNumber: serial,
		Subject:      pkix.Name{CommonName: "spinel-relay"},
		NotBefore:    time.Now().Add(-time.Hour),
		NotAfter:     time.Now().Add(10 * 365 * 24 * time.Hour),
		KeyUsage:     x509.KeyUsageKeyEncipherment | x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &priv.PublicKey, priv)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	certPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})
	keyDER, err := x509.MarshalECPrivateKey(priv)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	keyPEM := pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: keyDER})

	if err := os.MkdirAll(filepath.Dir(certPath), 0700); err != nil {
		return tls.Certificate{}, "", err
	}
	if err := os.WriteFile(certPath, certPEM, 0644); err != nil {
		return tls.Certificate{}, "", err
	}
	if err := os.WriteFile(keyPath, keyPEM, 0600); err != nil {
		return tls.Certificate{}, "", err
	}
	cert, err := tls.X509KeyPair(certPEM, keyPEM)
	if err != nil {
		return tls.Certificate{}, "", err
	}
	fp := sha256.Sum256(der)
	return cert, "sha256-" + hex.EncodeToString(fp[:]), nil
}

func runUDPStunLoop(pc net.PacketConn) {
	buf := make([]byte, 2048)
	for {
		n, addr, err := pc.ReadFrom(buf)
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return
			}
			continue
		}
		if n < 12 || string(buf[:8]) != "SPINELST" {
			continue
		}
		// Echo back JSON mapped address packet with original 8+4 byte nonce prefix: "SPINELOK" + nonce(4) + addr
		nonce := buf[8:12]
		resp := make([]byte, 12+len(addr.String()))
		copy(resp[:8], "SPINELOK")
		copy(resp[8:12], nonce)
		copy(resp[12:], addr.String())
		_, _ = pc.WriteTo(resp, addr)
	}
}

func main() {
	listenAddr := flag.String("listen", ":7443", "TLS control, relay & HTTPS OTA listen address")
	udpAddr := flag.String("udp", ":7444", "UDP STUN probe listen address")
	dataDir := flag.String("data", "/var/lib/spinel-relay", "Data and TLS certificate directory")
	otaDir := flag.String("ota", "", "Static OTA bundle directory served at /ota/ (defaults to <data>/ota)")
	otaPublic := flag.Bool("ota-public", false, "Allow unauthenticated /ota downloads (default false: logged-in device/account required)")
	allowRegister := flag.Bool("allow-register", true, "Allow new Spinel ID account registrations (set false after initial setup to lock registration)")
	flag.Parse()

	srv, err := NewRelayServer(*dataDir)
	if err != nil {
		log.Fatalf("init relay server: %v", err)
	}
	srv.allowRegister = *allowRegister
	resolvedOTA := *otaDir
	if resolvedOTA == "" {
		resolvedOTA = filepath.Join(*dataDir, "ota")
	}
	if err := srv.SetOTADir(resolvedOTA, *otaPublic); err != nil {
		log.Fatalf("init ota dir: %v", err)
	}

	cert, fp, err := ensureTLSCert(
		filepath.Join(*dataDir, "cert.pem"),
		filepath.Join(*dataDir, "key.pem"),
	)
	if err != nil {
		log.Fatalf("init TLS cert: %v", err)
	}

	udpPC, err := net.ListenPacket("udp", *udpAddr)
	if err != nil {
		log.Fatalf("listen UDP %s: %v", *udpAddr, err)
	}
	go runUDPStunLoop(udpPC)

	// Periodically reap orphaned unpaired relay tunnels older than 90s.
	go func() {
		ticker := time.NewTicker(30 * time.Second)
		defer ticker.Stop()
		for range ticker.C {
			cutoff := time.Now().Add(-90 * time.Second)
			srv.mu.Lock()
			for sid, p := range srv.tunnels {
				if p == nil || (p.a == nil && p.b == nil) || ((p.a == nil || p.b == nil) && !p.createdAt.IsZero() && p.createdAt.Before(cutoff)) {
					delete(srv.tunnels, sid)
				}
			}
			srv.mu.Unlock()
		}
	}()

	tlsCfg := &tls.Config{
		Certificates: []tls.Certificate{cert},
		MinVersion:   tls.VersionTLS13,
	}
	ln, err := tls.Listen("tcp", *listenAddr, tlsCfg)
	if err != nil {
		log.Fatalf("listen TLS %s: %v", *listenAddr, err)
	}

	log.Printf("spinel-relay listening TLS=%s UDP=%s", *listenAddr, *udpAddr)
	log.Printf("Server TLS Fingerprint: %s", fp)
	_ = os.WriteFile(filepath.Join(*dataDir, "fingerprint.txt"), []byte(fp+"\n"), 0644)

	connSem := make(chan struct{}, maxConcurrentConns)
	for {
		conn, err := ln.Accept()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return
			}
			continue
		}
		select {
		case connSem <- struct{}{}:
			go func(c net.Conn) {
				defer func() { <-connSem }()
				srv.handleConn(c)
			}(conn)
		default:
			_ = conn.Close()
		}
	}
}
