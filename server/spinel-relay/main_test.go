package main

import (
	"bufio"
	"crypto/tls"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func sendCtrl(t *testing.T, bw *bufio.Writer, v any) {
	t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	var hdr [5]byte
	hdr[0] = FrameControl
	binary.BigEndian.PutUint32(hdr[1:5], uint32(len(b)))
	if _, err := bw.Write(hdr[:]); err != nil {
		t.Fatal(err)
	}
	if _, err := bw.Write(b); err != nil {
		t.Fatal(err)
	}
	if err := bw.Flush(); err != nil {
		t.Fatal(err)
	}
}

func readResp(t *testing.T, br *bufio.Reader) map[string]any {
	t.Helper()
	ft, pl, err := readFrame(br, false)
	if err != nil {
		t.Fatal(err)
	}
	if ft != FrameControl {
		t.Fatalf("expected control frame, got %d", ft)
	}
	var m map[string]any
	if err := json.Unmarshal(pl, &m); err != nil {
		t.Fatal(err)
	}
	return m
}

func TestRelayAccountPairAndForward(t *testing.T) {
	dir := t.TempDir()
	srv, err := NewRelayServer(dir)
	if err != nil {
		t.Fatal(err)
	}
	cert, fp, err := ensureTLSCert(dir+"/cert.pem", dir+"/key.pem")
	if err != nil {
		t.Fatal(err)
	}
	if len(fp) < 16 {
		t.Fatalf("unexpected fingerprint: %s", fp)
	}

	ln, err := tls.Listen("tcp", "127.0.0.1:0", &tls.Config{Certificates: []tls.Certificate{cert}})
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go srv.handleConn(c)
		}
	}()

	dial := func() (*tls.Conn, *bufio.Reader, *bufio.Writer) {
		c, err := tls.Dial("tcp", ln.Addr().String(), &tls.Config{InsecureSkipVerify: true})
		if err != nil {
			t.Fatal(err)
		}
		return c, bufio.NewReader(c), bufio.NewWriter(c)
	}

	// Device A registers account + generates pair code
	c1, br1, bw1 := dial()
	defer c1.Close()
	sendCtrl(t, bw1, ControlMsg{
		Type:            "register",
		ReqID:           "1",
		Account:         "allen",
		Password:        "secret123",
		DeviceID:        "dev-desktop",
		DeviceName:      "HomeDesktop",
		AllowRemote:     true,
		AllowHostRemote: true,
	})
	r1 := readResp(t, br1)
	if r1["ok"] != true {
		t.Fatalf("register failed: %+v", r1)
	}
	if devs, ok := r1["devices"].([]any); !ok || len(devs) == 0 {
		t.Fatalf("expected devices list on register: %+v", r1)
	} else if d0, ok := devs[0].(map[string]any); !ok || d0["allow_host_remote"] != true {
		t.Fatalf("expected allow_host_remote=true on device record: %+v", devs[0])
	}
	tok1, _ := r1["token"].(string)

	sendCtrl(t, bw1, ControlMsg{Type: "pair_create", ReqID: "2"})
	r2 := readResp(t, br1)
	code, _ := r2["pair_code"].(string)
	if len(code) != 6 {
		t.Fatalf("invalid pair code: %v", code)
	}

	// Device B claims pair code
	c2, br2, bw2 := dial()
	defer c2.Close()
	sendCtrl(t, bw2, ControlMsg{
		Type:       "pair_claim",
		ReqID:      "3",
		PairCode:   code,
		DeviceID:   "dev-laptop",
		DeviceName: "TravelLaptop",
	})
	r3 := readResp(t, br2)
	if r3["ok"] != true || r3["account"] != "allen" {
		t.Fatalf("pair claim failed: %+v", r3)
	}
	tok2, _ := r3["token"].(string)

	// Open binary relay tunnel between two auxiliary TLS streams
	sidBytes := make([]byte, 16)
	for i := range sidBytes {
		sidBytes[i] = byte(i + 1)
	}
	sidHex := hex.EncodeToString(sidBytes)

	t1, tbr1, tbw1 := dial()
	defer t1.Close()
	sendCtrl(t, tbw1, ControlMsg{Type: "relay_join", ReqID: "j1", SessionID: sidHex, DeviceID: "dev-desktop", Token: tok1})
	if r := readResp(t, tbr1); r["ok"] != true {
		t.Fatalf("join1 failed: %+v", r)
	}

	t2, tbr2, tbw2 := dial()
	defer t2.Close()
	sendCtrl(t, tbw2, ControlMsg{Type: "relay_join", ReqID: "j2", SessionID: sidHex, DeviceID: "dev-laptop", Token: tok2, TargetDeviceID: "dev-desktop"})
	if r := readResp(t, tbr2); r["ok"] != true || r["paired"] != true {
		t.Fatalf("join2 failed: %+v", r)
	}

	// Send binary packet t2 -> t1
	msg := append(append([]byte{}, sidBytes...), []byte("hello-e2ee")...)
	var hdr [5]byte
	hdr[0] = FrameRelay
	binary.BigEndian.PutUint32(hdr[1:5], uint32(len(msg)))
	if _, err := tbw2.Write(hdr[:]); err != nil {
		t.Fatal(err)
	}
	if _, err := tbw2.Write(msg); err != nil {
		t.Fatal(err)
	}
	_ = tbw2.Flush()

	ft, got, err := readFrame(tbr1, true)
	if err != nil || ft != FrameRelay || string(got[16:]) != "hello-e2ee" {
		t.Fatalf("relay forward mismatch: err=%v ft=%d got=%q", err, ft, string(got))
	}
}

func TestUDPStunLoop(t *testing.T) {
	pc, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer pc.Close()
	go runUDPStunLoop(pc)

	c, err := net.Dial("udp", pc.LocalAddr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	_, _ = c.Write([]byte("SPINELST1234"))
	buf := make([]byte, 256)
	n, err := c.Read(buf)
	if err != nil {
		t.Fatal(err)
	}
	if string(buf[:12]) != "SPINELOK1234" || n <= 12 {
		t.Fatalf("unexpected stun reply: %q", string(buf[:n]))
	}
}

func TestEphemeralRpcPreservesHostOnline(t *testing.T) {
	srv, err := NewRelayServer(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	dial := func() (net.Conn, *bufio.Reader, *bufio.Writer) {
		a, b := net.Pipe()
		go srv.handleConn(a)
		return b, bufio.NewReader(b), bufio.NewWriter(b)
	}

	// Hostd registers & heartbeats on persistent connection
	hc, hbr, hbw := dial()
	defer hc.Close()
	sendCtrl(t, hbw, ControlMsg{
		Type: "register", ReqID: "r1", Account: "alice", Password: "secret123",
		DeviceID: "spinelos", DeviceName: "spinelos", AllowRemote: true, Role: "hostd",
	})
	resp := readResp(t, hbr)
	if resp["ok"] != true {
		t.Fatalf("host register failed: %+v", resp)
	}
	tok, _ := resp["token"].(string)
	sendCtrl(t, hbw, ControlMsg{Type: "heartbeat", ReqID: "hb", DeviceID: "spinelos", AllowRemote: true})
	_ = readResp(t, hbr)

	// Same device opens short-lived ephemeral pair_create RPC and closes
	rc, rbr, rbw := dial()
	sendCtrl(t, rbw, ControlMsg{
		Type: "login", ReqID: "p1", Account: "alice", Token: tok,
		DeviceID: "spinelos", AllowRemote: true, Ephemeral: true,
	})
	if r := readResp(t, rbr); r["ok"] != true {
		t.Fatalf("ephemeral login failed: %+v", r)
	}
	sendCtrl(t, rbw, ControlMsg{Type: "pair_create", ReqID: "p2"})
	pr := readResp(t, rbr)
	code, _ := pr["pair_code"].(string)
	_ = rc.Close()

	// Initiator claims pair code and lists devices -> spinelos MUST still be online: true
	mc, mbr, mbw := dial()
	defer mc.Close()
	sendCtrl(t, mbw, ControlMsg{
		Type: "pair_claim", ReqID: "c1", PairCode: code,
		DeviceID: "mac-1", DeviceName: "Mac", Ephemeral: true,
	})
	cr := readResp(t, mbr)
	if cr["ok"] != true {
		t.Fatalf("claim failed: %+v", cr)
	}
	devs, _ := cr["devices"].([]any)
	foundOnline := false
	for _, item := range devs {
		m, _ := item.(map[string]any)
		if m["device_id"] == "spinelos" && m["online"] == true {
			foundOnline = true
		}
	}
	if !foundOnline {
		t.Fatalf("expected spinelos online=true after ephemeral RPC close, got %+v", devs)
	}

	// Verify punch_offer -> punch_answer works even when initiator is ephemeral
	sid := "0123456789abcdef0123456789abcdef"
	sendCtrl(t, mbw, ControlMsg{
		Type: "punch_offer", ReqID: "o1", TargetDeviceID: "spinelos", SessionID: sid, EphemeralPub: "aa",
	})
	_, offerRaw, err := readFrame(hbr, false)
	if err != nil || !strings.Contains(string(offerRaw), `"type":"punch_offer"`) {
		t.Fatalf("host did not receive punch_offer: err=%v raw=%q", err, string(offerRaw))
	}
	if or := readResp(t, mbr); or["ok"] != true {
		t.Fatalf("punch_offer failed: %+v", or)
	}
	sendCtrl(t, hbw, ControlMsg{
		Type: "punch_answer", ReqID: "a1", TargetDeviceID: "mac-1", SessionID: sid, EphemeralPub: "bb",
	})
	_, ansRaw, err := readFrame(mbr, false)
	if err != nil || !strings.Contains(string(ansRaw), `"type":"punch_answer"`) {
		t.Fatalf("ephemeral initiator did not receive punch_answer: err=%v raw=%q", err, string(ansRaw))
	}
	if ar := readResp(t, hbr); ar["ok"] != true {
		t.Fatalf("punch_answer failed: %+v", ar)
	}
}

func TestRelayOTAHTTPMultiplex(t *testing.T) {
	dir := t.TempDir()
	srv, err := NewRelayServer(dir)
	if err != nil {
		t.Fatal(err)
	}
	otaDir := filepath.Join(dir, "ota")
	if err := srv.SetOTADir(otaDir, false); err != nil {
		t.Fatal(err)
	}
	manifest := `{"version":"0.2.0","bundle":"spinelos-ota-0.2.0.tar.zst"}`
	if err := os.WriteFile(filepath.Join(otaDir, "latest.json"), []byte(manifest), 0644); err != nil {
		t.Fatal(err)
	}

	cert, _, err := ensureTLSCert(filepath.Join(dir, "cert.pem"), filepath.Join(dir, "key.pem"))
	if err != nil {
		t.Fatal(err)
	}
	ln, err := tls.Listen("tcp", "127.0.0.1:0", &tls.Config{Certificates: []tls.Certificate{cert}})
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go srv.handleConn(c)
		}
	}()

	// Register an account + device first so we can verify account-gated OTA access.
	c, err := tls.Dial("tcp", ln.Addr().String(), &tls.Config{InsecureSkipVerify: true})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	bw := bufio.NewWriter(c)
	br := bufio.NewReader(c)
	sendCtrl(t, bw, ControlMsg{
		Type: "register", ReqID: "1", Account: "otauser", Password: "secret123", DeviceID: "d1",
	})
	regResp := readResp(t, br)
	if regResp["ok"] != true {
		t.Fatalf("binary control register failed: %+v", regResp)
	}
	tok, _ := regResp["token"].(string)

	httpClient := &http.Client{
		Transport: &http.Transport{
			TLSClientConfig: &tls.Config{InsecureSkipVerify: true},
		},
	}
	baseURL := "https://" + ln.Addr().String()

	// 1. Unauthenticated /ota/latest.json must fail with 401
	unauthResp, err := httpClient.Get(baseURL + "/ota/latest.json")
	if err != nil {
		t.Fatalf("GET unauth failed: %v", err)
	}
	_ = unauthResp.Body.Close()
	if unauthResp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("expected 401 for unauthenticated /ota/latest.json, got %d", unauthResp.StatusCode)
	}

	// 2. Device token auth succeeds
	req, _ := http.NewRequest(http.MethodGet, baseURL+"/ota/latest.json", nil)
	req.Header.Set("X-Spinel-Device-ID", "d1")
	req.Header.Set("X-Spinel-Token", tok)
	resp, err := httpClient.Do(req)
	if err != nil {
		t.Fatalf("GET /ota/latest.json with device token failed: %v", err)
	}
	body, _ := io.ReadAll(resp.Body)
	_ = resp.Body.Close()
	if resp.StatusCode != http.StatusOK || string(body) != manifest {
		t.Fatalf("unexpected /ota/latest.json response status=%d body=%q", resp.StatusCode, string(body))
	}

	// 3. Basic Auth with account credentials also succeeds
	basicReq, _ := http.NewRequest(http.MethodGet, baseURL+"/ota/latest.json", nil)
	basicReq.SetBasicAuth("otauser", "secret123")
	basicResp, err := httpClient.Do(basicReq)
	if err != nil {
		t.Fatalf("GET /ota/latest.json with Basic Auth failed: %v", err)
	}
	_ = basicResp.Body.Close()
	if basicResp.StatusCode != http.StatusOK {
		t.Fatalf("expected 200 for Basic Auth /ota/latest.json, got %d", basicResp.StatusCode)
	}

	// 4. Directory listing must return 404 even when authorized
	dirReq, _ := http.NewRequest(http.MethodGet, baseURL+"/ota/", nil)
	dirReq.Header.Set("X-Spinel-Device-ID", "d1")
	dirReq.Header.Set("X-Spinel-Token", tok)
	dirResp, err := httpClient.Do(dirReq)
	if err != nil {
		t.Fatalf("GET /ota/ failed: %v", err)
	}
	_ = dirResp.Body.Close()
	if dirResp.StatusCode != http.StatusNotFound {
		t.Fatalf("expected 404 for /ota/ dir listing, got %d", dirResp.StatusCode)
	}
}

func TestRelayJoinRejectsCrossAccountAndFullTunnel(t *testing.T) {
	srv, err := NewRelayServer(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	dial := func() (net.Conn, *bufio.Reader, *bufio.Writer) {
		a, b := net.Pipe()
		go srv.handleConn(a)
		return b, bufio.NewReader(b), bufio.NewWriter(b)
	}
	ensureDev := func(account, devID string, isNewAccount bool) string {
		c, br, bw := dial()
		defer c.Close()
		msgType := "login"
		if isNewAccount {
			msgType = "register"
		}
		sendCtrl(t, bw, ControlMsg{
			Type: msgType, ReqID: "reg-" + devID, Account: account, Password: "secret123", DeviceID: devID,
		})
		r := readResp(t, br)
		if r["ok"] != true {
			t.Fatalf("%s %s failed: %+v", msgType, devID, r)
		}
		tok, _ := r["token"].(string)
		return tok
	}

	tokA1 := ensureDev("alice", "alice-1", true)
	tokA2 := ensureDev("alice", "alice-2", false)
	tokA3 := ensureDev("alice", "alice-3", false)
	tokMallory := ensureDev("mallory", "mallory-1", true)

	sidHex := "fedcba9876543210fedcba9876543210"
	sidBytes, _ := hex.DecodeString(sidHex)

	// alice-1 & alice-2 form a paired relay tunnel
	c1, br1, bw1 := dial()
	defer c1.Close()
	sendCtrl(t, bw1, ControlMsg{Type: "relay_join", ReqID: "j1", SessionID: sidHex, DeviceID: "alice-1", Token: tokA1})
	if r := readResp(t, br1); r["ok"] != true {
		t.Fatalf("alice-1 join failed: %+v", r)
	}

	c2, br2, bw2 := dial()
	defer c2.Close()
	sendCtrl(t, bw2, ControlMsg{Type: "relay_join", ReqID: "j2", SessionID: sidHex, DeviceID: "alice-2", Token: tokA2})
	if r := readResp(t, br2); r["ok"] != true || r["paired"] != true {
		t.Fatalf("alice-2 join failed: %+v", r)
	}

	// Attacker from another account omitting TargetDeviceID must be rejected, and closing attacker conn must not tear down alice's tunnel
	cm, brm, bwm := dial()
	sendCtrl(t, bwm, ControlMsg{Type: "relay_join", ReqID: "jm", SessionID: sidHex, DeviceID: "mallory-1", Token: tokMallory})
	rm := readResp(t, brm)
	if rm["ok"] != false {
		t.Fatalf("expected cross-account relay_join rejection, got %+v", rm)
	}
	_ = cm.Close()

	// Third device from same account must also be rejected when tunnel already has 2 peers
	c3, br3, bw3 := dial()
	sendCtrl(t, bw3, ControlMsg{Type: "relay_join", ReqID: "j3", SessionID: sidHex, DeviceID: "alice-3", Token: tokA3})
	r3 := readResp(t, br3)
	if r3["ok"] != false {
		t.Fatalf("expected full tunnel rejection, got %+v", r3)
	}
	_ = c3.Close()

	// Legitimate alice-1 -> alice-2 relay frame still delivers intact
	msgPayload := append(append([]byte{}, sidBytes...), []byte("hello-alice")...)
	var hdr [5]byte
	hdr[0] = FrameRelay
	binary.BigEndian.PutUint32(hdr[1:5], uint32(len(msgPayload)))
	if _, err := bw1.Write(hdr[:]); err != nil {
		t.Fatal(err)
	}
	if _, err := bw1.Write(msgPayload); err != nil {
		t.Fatal(err)
	}
	if err := bw1.Flush(); err != nil {
		t.Fatal(err)
	}
	ft, pl, err := readFrame(br2, true)
	if err != nil || ft != FrameRelay || string(pl[16:]) != "hello-alice" {
		t.Fatalf("relay delivery broken after rejected joins: err=%v ft=%d pl=%q", err, ft, string(pl))
	}
}

func TestPasswordLegacyMigrationAndRateLimits(t *testing.T) {
	dir := t.TempDir()
	srv, err := NewRelayServer(dir)
	if err != nil {
		t.Fatal(err)
	}
	dial := func() (net.Conn, *bufio.Reader, *bufio.Writer) {
		a, b := net.Pipe()
		go srv.handleConn(a)
		return b, bufio.NewReader(b), bufio.NewWriter(b)
	}

	// Seed a legacy 4096-round SHA-256 account directly
	salt := "00112233445566778899aabbccddeeff"
	srv.mu.Lock()
	srv.accounts["legacy"] = &Account{
		Name:         "legacy",
		SaltHex:      salt,
		PasswordHash: legacyHashPassword("secret123", salt),
		CreatedAt:    1700000000,
	}
	srv.pairCodes["000000"] = &PairCode{Code: "000000", Account: "legacy", ExpiresAt: 100}
	srv.mu.Unlock()

	// Legacy login succeeds and transparently upgrades password hash to PBKDF2-SHA256
	c1, br1, bw1 := dial()
	defer c1.Close()
	sendCtrl(t, bw1, ControlMsg{
		Type: "login", ReqID: "l1", Account: "legacy", Password: "secret123", DeviceID: "legacy-dev",
	})
	lr := readResp(t, br1)
	if lr["ok"] != true {
		t.Fatalf("legacy password login failed: %+v", lr)
	}
	srv.mu.RLock()
	upgradedHash := srv.accounts["legacy"].PasswordHash
	srv.mu.RUnlock()
	if !strings.HasPrefix(upgradedHash, pbkdf2Prefix) {
		t.Fatalf("expected upgraded PBKDF2 hash, got %q", upgradedHash)
	}

	// pair_create prunes expired codes and issues a fresh 6-digit code
	sendCtrl(t, bw1, ControlMsg{Type: "pair_create", ReqID: "pc1"})
	pcr := readResp(t, br1)
	if pcr["ok"] != true {
		t.Fatalf("pair_create failed: %+v", pcr)
	}
	srv.mu.RLock()
	_, expiredStillPresent := srv.pairCodes["000000"]
	srv.mu.RUnlock()
	if expiredStillPresent {
		t.Fatalf("expired pair code was not pruned")
	}

	// Locking registration blocks new registrations while existing accounts + pair_claim work
	srv.allowRegister = false
	sendCtrl(t, bw1, ControlMsg{
		Type: "register", ReqID: "r-lock", Account: "newuser", Password: "password123", DeviceID: "d-new",
	})
	rr := readResp(t, br1)
	if rr["ok"] != false {
		t.Fatalf("expected register rejection when allowRegister=false, got %+v", rr)
	}

	// Exceeding 6 pair_claim attempts triggers per-IP rate limit
	for i := 0; i < 6; i++ {
		sendCtrl(t, bw1, ControlMsg{Type: "pair_claim", ReqID: "guess", PairCode: "999999", DeviceID: "d-new"})
		_ = readResp(t, br1)
	}
	sendCtrl(t, bw1, ControlMsg{Type: "pair_claim", ReqID: "guess7", PairCode: "999999", DeviceID: "d-new"})
	rlResp := readResp(t, br1)
	if rlResp["ok"] != false || !strings.Contains(rlResp["error"].(string), "频繁") {
		t.Fatalf("expected rate-limit error on 7th pair_claim, got %+v", rlResp)
	}
}

func TestRelayEarlyFrameBufferedUntilPeerJoins(t *testing.T) {
	dir := t.TempDir()
	srv, err := NewRelayServer(dir)
	if err != nil {
		t.Fatal(err)
	}
	dial := func() (net.Conn, *bufio.Reader, *bufio.Writer) {
		a, b := net.Pipe()
		go srv.handleConn(a)
		return b, bufio.NewReader(b), bufio.NewWriter(b)
	}

	c1, br1, bw1 := dial()
	defer c1.Close()
	sendCtrl(t, bw1, ControlMsg{
		Type: "register", ReqID: "r1", Account: "alice", Password: "password123",
		DeviceID: "dev-client", DeviceName: "Mac",
	})
	resp1 := readResp(t, br1)
	if resp1["ok"] != true {
		t.Fatalf("register failed: %+v", resp1)
	}
	tok1 := resp1["token"].(string)

	sendCtrl(t, bw1, ControlMsg{Type: "pair_create", ReqID: "p1"})
	pResp := readResp(t, br1)
	pairCode := pResp["pair_code"].(string)

	c2, br2, bw2 := dial()
	defer c2.Close()
	sendCtrl(t, bw2, ControlMsg{
		Type: "pair_claim", ReqID: "pc1", PairCode: pairCode, DeviceID: "dev-host", DeviceName: "Spinel",
	})
	claimResp := readResp(t, br2)
	if claimResp["ok"] != true {
		t.Fatalf("pair_claim failed: %+v", claimResp)
	}
	tok2 := claimResp["token"].(string)

	sidBytes := make([]byte, 16)
	for i := range sidBytes {
		sidBytes[i] = byte(0xA0 + i)
	}
	sidHex := hex.EncodeToString(sidBytes)

	// Peer 1 joins first (not paired yet) and immediately writes a binary FrameRelay config frame.
	t1, tbr1, tbw1 := dial()
	defer t1.Close()
	sendCtrl(t, tbw1, ControlMsg{Type: "relay_join", ReqID: "j1", SessionID: sidHex, DeviceID: "dev-client", Token: tok1})
	jr1 := readResp(t, tbr1)
	if jr1["ok"] != true || jr1["paired"] != false {
		t.Fatalf("expected paired=false for first join, got %+v", jr1)
	}

	earlyMsg := append(append([]byte{}, sidBytes...), []byte("session-config-early")...)
	var hdr [5]byte
	hdr[0] = FrameRelay
	binary.BigEndian.PutUint32(hdr[1:5], uint32(len(earlyMsg)))
	if _, err := tbw1.Write(hdr[:]); err != nil {
		t.Fatal(err)
	}
	if _, err := tbw1.Write(earlyMsg); err != nil {
		t.Fatal(err)
	}
	if err := tbw1.Flush(); err != nil {
		t.Fatal(err)
	}

	// Ensure server processes the early FrameRelay before Peer 2 sends relay_join.
	// Since net.Pipe is synchronous on reads inside srv.handleConn, wait briefly via an RPC on c1
	// or short sleep; a ping/device_list on c1 doesn't sync t1, so poll pair.pending under mutex.
	for i := 0; i < 50; i++ {
		srv.mu.RLock()
		pair := srv.tunnels[sidHex]
		nPending := 0
		if pair != nil {
			nPending = len(pair.pending)
		}
		srv.mu.RUnlock()
		if nPending > 0 {
			break
		}
		time.Sleep(2 * time.Millisecond)
	}

	// Peer 2 joins second: must receive relay_join resp FIRST, then buffered FrameRelay packet.
	t2, tbr2, tbw2 := dial()
	defer t2.Close()
	sendCtrl(t, tbw2, ControlMsg{Type: "relay_join", ReqID: "j2", SessionID: sidHex, DeviceID: "dev-host", Token: tok2})
	jr2 := readResp(t, tbr2)
	if jr2["ok"] != true || jr2["paired"] != true {
		t.Fatalf("expected paired=true for second join, got %+v", jr2)
	}
	ft, got, err := readFrame(tbr2, true)
	if err != nil || ft != FrameRelay || string(got[16:]) != "session-config-early" {
		t.Fatalf("expected flushed early FrameRelay after join resp, err=%v ft=%d got=%q", err, ft, string(got))
	}
}

func TestRelayDisconnectClosesPairedPeer(t *testing.T) {
	srv, err := NewRelayServer(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	dial := func() (net.Conn, *bufio.Reader, *bufio.Writer) {
		a, b := net.Pipe()
		go srv.handleConn(a)
		return b, bufio.NewReader(b), bufio.NewWriter(b)
	}

	c1, br1, bw1 := dial()
	defer c1.Close()
	sendCtrl(t, bw1, ControlMsg{
		Type: "register", ReqID: "r1", Account: "bob", Password: "password123", DeviceID: "bob-1",
	})
	r1 := readResp(t, br1)
	if r1["ok"] != true {
		t.Fatalf("register failed: %+v", r1)
	}
	tok1 := r1["token"].(string)

	c2, br2, bw2 := dial()
	defer c2.Close()
	sendCtrl(t, bw2, ControlMsg{
		Type: "login", ReqID: "l2", Account: "bob", Password: "password123", DeviceID: "bob-2",
	})
	r2 := readResp(t, br2)
	if r2["ok"] != true {
		t.Fatalf("login failed: %+v", r2)
	}
	tok2 := r2["token"].(string)

	sidHex := "11223344556677889900aabbccddeeff"
	t1, tbr1, tbw1 := dial()
	defer t1.Close()
	sendCtrl(t, tbw1, ControlMsg{Type: "relay_join", ReqID: "j1", SessionID: sidHex, DeviceID: "bob-1", Token: tok1})
	if jr := readResp(t, tbr1); jr["ok"] != true {
		t.Fatalf("join1 failed: %+v", jr)
	}

	t2, tbr2, tbw2 := dial()
	defer t2.Close()
	sendCtrl(t, tbw2, ControlMsg{Type: "relay_join", ReqID: "j2", SessionID: sidHex, DeviceID: "bob-2", Token: tok2})
	if jr := readResp(t, tbr2); jr["ok"] != true || jr["paired"] != true {
		t.Fatalf("join2 failed: %+v", jr)
	}

	// Closing t1 must promptly close t2 so the paired peer detects disconnect without waiting for 90s idle timeout.
	_ = t1.Close()
	_ = t2.SetReadDeadline(time.Now().Add(2 * time.Second))
	_, _, err = readFrame(tbr2, true)
	if err == nil {
		t.Fatalf("expected t2 read to fail after paired peer t1 disconnected")
	}
	if ne, ok := err.(net.Error); ok && ne.Timeout() {
		t.Fatalf("t2 timed out instead of receiving prompt close after peer disconnect")
	}
}

func TestRelayPreAuthFrameLimitAndRejoinNoLeak(t *testing.T) {
	// 1. Pre-auth / control frame > 64 KiB must be rejected immediately without allocating 8 MiB.
	var hdr [5]byte
	hdr[0] = FrameControl
	binary.BigEndian.PutUint32(hdr[1:5], MaxControlFrameBytes+1)
	if _, _, err := readFrame(bufio.NewReader(strings.NewReader(string(hdr[:]))), false); err == nil {
		t.Fatalf("expected oversized control frame to be rejected")
	}
	hdr[0] = FrameRelay
	binary.BigEndian.PutUint32(hdr[1:5], 128)
	if _, _, err := readFrame(bufio.NewReader(strings.NewReader(string(hdr[:]))), false); err == nil {
		t.Fatalf("expected pre-join FrameRelay to be rejected")
	}

	// 2. Repeated relay_join with different SessionIDs on one connection must not leak prior s.tunnels entries.
	dir := t.TempDir()
	srv, err := NewRelayServer(dir)
	if err != nil {
		t.Fatal(err)
	}
	cert, _, err := ensureTLSCert(dir+"/cert.pem", dir+"/key.pem")
	if err != nil {
		t.Fatal(err)
	}
	ln, err := tls.Listen("tcp", "127.0.0.1:0", &tls.Config{Certificates: []tls.Certificate{cert}})
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go srv.handleConn(c)
		}
	}()
	c, err := tls.Dial("tcp", ln.Addr().String(), &tls.Config{InsecureSkipVerify: true})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	br, bw := bufio.NewReader(c), bufio.NewWriter(c)
	sendCtrl(t, bw, ControlMsg{Type: "register", ReqID: "r1", Account: "leaktest", Password: "password123", DeviceID: "d1"})
	r := readResp(t, br)
	tok, _ := r["token"].(string)

	for i := 0; i < 4; i++ {
		sid := strings.Repeat(string(rune('a'+i)), 32)
		sendCtrl(t, bw, ControlMsg{Type: "relay_join", ReqID: "j", SessionID: sid, DeviceID: "d1", Token: tok})
		if jr := readResp(t, br); jr["ok"] != true {
			t.Fatalf("relay_join %d failed: %+v", i, jr)
		}
	}
	srv.mu.RLock()
	tunnelCount := len(srv.tunnels)
	srv.mu.RUnlock()
	if tunnelCount != 1 {
		t.Fatalf("expected 1 active tunnel after rejoins, got %d (leaked)", tunnelCount)
	}
}
