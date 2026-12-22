package main

import (
	"bytes"
	"context"
	"crypto/sha1"
	"crypto/tls"
	"encoding/base64"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	wsGUID         = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
	maxHeaderBytes = 8192
	maxWSFrameSize = 65536
	connSetBuckets = 64
	seenSetBuckets = 64
	maxLatSamples  = 4096
)

var (
	resp200Close = []byte("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
	resp200KA    = []byte("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: keep-alive\r\n\r\nok")
	resp503Close = []byte("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 5\r\nConnection: close\r\n\r\nretry")
	stopReqWire  = []byte("GET /__stop HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
	wsCloseEmpty = []byte{0x88, 0x00}
	bodyOK       = []byte("ok")
	bodyRetry    = []byte("retry")
	crlfCRLF     = []byte("\r\n\r\n")
	getPrefix    = []byte("GET ")
	stopPath     = []byte("/__stop")
	wfPrefix     = []byte("/wf/")
	http1Prefix  = []byte("HTTP/1.")
)

var bufPool = sync.Pool{
	New: func() any {
		b := make([]byte, 512)
		return &b
	},
}

func getBuf() *[]byte {
	return bufPool.Get().(*[]byte)
}

func putBuf(bp *[]byte) {
	if bp == nil {
		return
	}
	if cap(*bp) == 512 {
		*bp = (*bp)[:512]
		bufPool.Put(bp)
	}
}

func main() {
	os.Exit(run(os.Args[1:]))
}

func run(args []string) int {
	if len(args) == 0 {
		fmt.Fprintln(os.Stderr, "usage: go-c10k <http-server|http-client|ws-server|ws-client|stop> [--flags]")
		return 2
	}
	sub := args[0]
	flags := parseFlags(args[1:])

	switch sub {
	case "http-server":
		port := uint16(flagUint64(flags, "port", 0))
		shards := clampUint64(flagUint64(flags, "shards", 1), 1, 63)
		mode := flagStr(flags, "mode", "barrier")
		if mode != "barrier" && mode != "active" && mode != "reconnect" && mode != "delay" {
			fmt.Fprintf(os.Stderr, "error: unknown --mode %q (expected barrier, active, reconnect, delay)\n", mode)
			return 2
		}
		driver := flagStr(flags, "driver", "goroutine")
		if driver != "goroutine" && driver != "nethttp" {
			fmt.Fprintf(os.Stderr, "error: unknown --driver %q (expected goroutine or nethttp)\n", driver)
			return 2
		}
		target := flagUint64(flags, "target", 1000)
		delayMs := flagUint64(flags, "delay-ms", 0)
		retry503 := flagUint64(flags, "retry-503", 0) != 0
		timeoutMs := flagUint64(flags, "timeout-ms", 60000)
		readyFile := flagStr(flags, "ready-file", "")

		var snap counterSnap
		if driver == "nethttp" {
			snap = runHTTPServerNetHTTP(port, shards, mode, target, delayMs, retry503, timeoutMs, readyFile)
		} else {
			snap = runHTTPServerGoroutine(port, shards, mode, target, delayMs, retry503, timeoutMs, readyFile)
		}
		fmt.Fprintf(os.Stdout,
			"{\"suite\":\"http\",\"role\":\"server\",\"impl\":%q,\"mode\":%q,\"target\":%d,\"shards\":%d,\"peak_open\":%d,\"barrier_met\":%t,\"completed\":%d,\"failed\":%d,\"rss_kib\":%d,\"cpu_ms\":%d}\n",
			implName(driver), mode, target, shards, snap.peak, snap.released, snap.completed, snap.failed, readVmHWMKiB(), readCPUMs(),
		)
		needBarrier := (mode == "barrier" || mode == "active") && target > 0
		if snap.failed > 0 || (needBarrier && !snap.released) {
			return 1
		}
		return 0

	case "http-client":
		port := uint16(flagUint64(flags, "port", 18080))
		shards := clampUint64(flagUint64(flags, "shards", 1), 1, 63)
		mode := flagStr(flags, "mode", "barrier")
		if mode != "barrier" && mode != "active" && mode != "reconnect" && mode != "delay" {
			fmt.Fprintf(os.Stderr, "error: unknown --mode %q (expected barrier, active, reconnect, delay)\n", mode)
			return 2
		}
		driver := flagStr(flags, "driver", "goroutine")
		if driver != "goroutine" && driver != "nethttp" {
			fmt.Fprintf(os.Stderr, "error: unknown --driver %q (expected goroutine or nethttp)\n", driver)
			return 2
		}
		target := flagUint64(flags, "target", 1000)
		totalIn := flagUint64(flags, "total", target)
		total := target
		if mode == "reconnect" && totalIn > target {
			total = totalIn
		}
		rounds := flagUint64(flags, "rounds", 1)
		if rounds == 0 {
			rounds = 1
		}
		timeoutMs := flagUint64(flags, "timeout-ms", 60000)

		var res clientResult
		if driver == "nethttp" {
			res = runHTTPClientNetHTTP(port, shards, mode, target, total, rounds, timeoutMs)
		} else {
			res = runHTTPClientGoroutine(port, shards, mode, target, total, rounds, timeoutMs)
		}
		fmt.Fprintf(os.Stdout,
			"{\"suite\":\"http\",\"role\":\"client\",\"impl\":%q,\"mode\":%q,\"driver\":%q,\"target\":%d,\"total\":%d,\"rounds\":%d,\"shards\":%d,\"peak_open\":%d,\"completed\":%d,\"failed\":%d,\"wall_ms\":%d,\"rps\":%d,\"p50_us\":%d,\"p99_us\":%d,\"checksum\":%d,\"rss_kib\":%d,\"cpu_ms\":%d}\n",
			implName(driver), mode, driver, target, total, rounds, shards, res.snap.peak, res.snap.completed, res.snap.failed, res.wallMs, res.rps, res.p50Us, res.p99Us, res.snap.checksum, readVmHWMKiB(), readCPUMs(),
		)
		expected := target
		switch mode {
		case "active":
			expected = target * rounds
		case "reconnect":
			expected = total
		}
		if res.snap.failed > 0 || res.snap.completed != expected {
			return 1
		}
		return 0

	case "ws-server":
		port := uint16(flagUint64(flags, "port", 0))
		shards := clampUint64(flagUint64(flags, "shards", 1), 1, 63)
		driver := flagStr(flags, "driver", "goroutine")
		if driver != "goroutine" && driver != "nethttp" {
			fmt.Fprintf(os.Stderr, "error: unknown --driver %q (expected goroutine or nethttp)\n", driver)
			return 2
		}
		target := flagUint64(flags, "target", 1000)
		timeoutMs := flagUint64(flags, "timeout-ms", 60000)
		readyFile := flagStr(flags, "ready-file", "")

		snap := runWSServer(port, shards, target, timeoutMs, readyFile)
		fmt.Fprintf(os.Stdout,
			"{\"suite\":\"ws\",\"role\":\"server\",\"impl\":%q,\"target\":%d,\"shards\":%d,\"peak_open\":%d,\"barrier_met\":%t,\"closed_conns\":%d,\"frames_ok\":%d,\"failed\":%d,\"rss_kib\":%d,\"cpu_ms\":%d}\n",
			implName(driver), target, shards, snap.peak, snap.released, snap.completed, snap.framesOK, snap.failed, readVmHWMKiB(), readCPUMs(),
		)
		if snap.failed > 0 || (target > 0 && !snap.released) {
			return 1
		}
		return 0

	case "ws-client":
		port := uint16(flagUint64(flags, "port", 18080))
		shards := clampUint64(flagUint64(flags, "shards", 1), 1, 63)
		driver := flagStr(flags, "driver", "goroutine")
		if driver != "goroutine" && driver != "nethttp" {
			fmt.Fprintf(os.Stderr, "error: unknown --driver %q (expected goroutine or nethttp)\n", driver)
			return 2
		}
		target := flagUint64(flags, "target", 1000)
		rounds := flagUint64(flags, "rounds", 1)
		timeoutMs := flagUint64(flags, "timeout-ms", 60000)

		res := runWSClient(port, shards, target, rounds, timeoutMs)
		fmt.Fprintf(os.Stdout,
			"{\"suite\":\"ws\",\"role\":\"client\",\"impl\":%q,\"target\":%d,\"rounds\":%d,\"shards\":%d,\"peak_open\":%d,\"completed\":%d,\"frames_ok\":%d,\"failed\":%d,\"wall_ms\":%d,\"p50_us\":%d,\"p99_us\":%d,\"checksum\":%d,\"rss_kib\":%d,\"cpu_ms\":%d}\n",
			implName(driver), target, rounds, shards, res.snap.peak, res.snap.completed, res.snap.framesOK, res.snap.failed, res.wallMs, res.p50Us, res.p99Us, res.snap.checksum, readVmHWMKiB(), readCPUMs(),
		)
		if res.snap.failed > 0 || res.snap.completed != target || res.snap.framesOK != target*rounds {
			return 1
		}
		return 0

	case "stop":
		port := uint16(flagUint64(flags, "port", 18080))
		sendStop(port)
		return 0

	default:
		fmt.Fprintf(os.Stderr, "error: unknown subcommand %q\n", sub)
		return 2
	}
}

func implName(driver string) string {
	if driver == "nethttp" {
		return "go-nethttp"
	}
	return "go-goroutine"
}

func parseFlags(args []string) map[string]string {
	m := make(map[string]string, len(args))
	for i := 0; i < len(args); i++ {
		a := args[i]
		if !strings.HasPrefix(a, "--") || len(a) == 2 {
			continue
		}
		rest := a[2:]
		if eq := strings.IndexByte(rest, '='); eq >= 0 {
			m[rest[:eq]] = rest[eq+1:]
		} else if i+1 < len(args) {
			m[rest] = args[i+1]
			i++
		}
	}
	return m
}

func flagStr(m map[string]string, name, def string) string {
	if v, ok := m[name]; ok {
		return v
	}
	return def
}

func flagUint64(m map[string]string, name string, def uint64) uint64 {
	raw, ok := m[name]
	if !ok || raw == "" {
		return def
	}
	v, err := strconv.ParseUint(raw, 10, 64)
	if err != nil {
		return def
	}
	return v
}

func clampUint64(v, lo, hi uint64) uint64 {
	if v < lo {
		return lo
	}
	if v > hi {
		return hi
	}
	return v
}

func loopbackAddr(shard uint64) string {
	return "127.0.0." + strconv.FormatUint(1+(shard%250), 10)
}

func shardShare(total, shards, s uint64) uint64 {
	base := total / shards
	if s < total%shards {
		return base + 1
	}
	return base
}

func mix64(x uint64) uint64 {
	z := x + 0x9e3779b97f4a7c15
	a := (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	b := (a ^ (a >> 27)) * 0x94d049bb133111eb
	return b ^ (b >> 31)
}

func checksumTag(id, val uint64) uint64 {
	return mix64(id ^ mix64(val))
}

func wsMaskFor(id, round uint64) [4]byte {
	m := mix64(id ^ mix64(round+1))
	b := [4]byte{byte(m), byte(m >> 8), byte(m >> 16), byte(m >> 24)}
	if b == [4]byte{} {
		return [4]byte{1, 2, 3, 4}
	}
	return b
}

func wsNonceFor(id uint64) [16]byte {
	lo := mix64(id + 0x1234)
	hi := mix64(lo ^ 0x5678)
	var out [16]byte
	binary.LittleEndian.PutUint64(out[0:8], lo)
	binary.LittleEndian.PutUint64(out[8:16], hi)
	return out
}

func computeWSAccept(key string) string {
	h := sha1.New()
	_, _ = io.WriteString(h, key)
	_, _ = io.WriteString(h, wsGUID)
	var sum [sha1.Size]byte
	return base64.StdEncoding.EncodeToString(h.Sum(sum[:0]))
}

type counters struct {
	inFlight  atomic.Uint64
	peak      atomic.Uint64
	released  atomic.Uint32
	stopped   atomic.Uint32
	completed atomic.Uint64
	failed    atomic.Uint64
	framesOK  atomic.Uint64
	checksum  atomic.Uint64
}

type counterSnap struct {
	peak      uint64
	released  bool
	completed uint64
	failed    uint64
	framesOK  uint64
	checksum  uint64
}

func (c *counters) enter() uint64 {
	cur := c.inFlight.Add(1)
	for {
		prev := c.peak.Load()
		if cur <= prev {
			break
		}
		if c.peak.CompareAndSwap(prev, cur) {
			break
		}
	}
	return cur
}

func (c *counters) leave() {
	c.inFlight.Add(^uint64(0))
}

func (c *counters) isStopped() bool {
	return c.stopped.Load() != 0
}

func (c *counters) isReleased() bool {
	return c.released.Load() != 0
}

func (c *counters) snapshot() counterSnap {
	return counterSnap{
		peak:      c.peak.Load(),
		released:  c.released.Load() != 0,
		completed: c.completed.Load(),
		failed:    c.failed.Load(),
		framesOK:  c.framesOK.Load(),
		checksum:  c.checksum.Load(),
	}
}

type barrier struct {
	ch   chan struct{}
	once sync.Once
	ctrs *counters
}

func newBarrier(ctrs *counters, preReleased bool) *barrier {
	b := &barrier{
		ch:   make(chan struct{}),
		ctrs: ctrs,
	}
	if preReleased {
		b.release()
	}
	return b
}

func (b *barrier) release() {
	b.ctrs.released.Store(1)
	b.once.Do(func() { close(b.ch) })
}

type connBucket struct {
	mu     sync.Mutex
	closed bool
	m      map[net.Conn]struct{}
}

type connSet struct {
	seq     atomic.Uint64
	buckets [connSetBuckets]connBucket
}

func (cs *connSet) add(c net.Conn) (uint64, bool) {
	idx := cs.seq.Add(1) & (connSetBuckets - 1)
	b := &cs.buckets[idx]
	b.mu.Lock()
	if b.closed {
		b.mu.Unlock()
		return 0, false
	}
	if b.m == nil {
		b.m = make(map[net.Conn]struct{})
	}
	b.m[c] = struct{}{}
	b.mu.Unlock()
	return idx, true
}

func (cs *connSet) remove(idx uint64, c net.Conn) {
	b := &cs.buckets[idx]
	b.mu.Lock()
	delete(b.m, c)
	b.mu.Unlock()
}

func (cs *connSet) closeAll() {
	for i := range cs.buckets {
		b := &cs.buckets[i]
		b.mu.Lock()
		b.closed = true
		for c := range b.m {
			_ = c.Close()
		}
		b.m = nil
		b.mu.Unlock()
	}
}

type seenBucket struct {
	mu sync.Mutex
	m  map[uint64]struct{}
}

type seenSet struct {
	buckets [seenSetBuckets]seenBucket
}

func (s *seenSet) markFirst(id uint64) bool {
	b := &s.buckets[mix64(id)&(seenSetBuckets-1)]
	b.mu.Lock()
	if b.m == nil {
		b.m = make(map[uint64]struct{})
	}
	if _, exists := b.m[id]; exists {
		b.mu.Unlock()
		return false
	}
	b.m[id] = struct{}{}
	b.mu.Unlock()
	return true
}

type latRecorder struct {
	stride  uint64
	seq     atomic.Uint64
	mu      sync.Mutex
	samples []uint64
}

func newLatRecorder(total uint64) *latRecorder {
	stride := total / maxLatSamples
	if stride == 0 {
		stride = 1
	}
	return &latRecorder{stride: stride}
}

func (lr *latRecorder) record(dt time.Duration) {
	n := lr.seq.Add(1) - 1
	if n%lr.stride != 0 {
		return
	}
	us := uint64(0)
	if dt > 0 {
		us = uint64(dt.Microseconds())
	}
	lr.mu.Lock()
	if len(lr.samples) < maxLatSamples {
		lr.samples = append(lr.samples, us)
	}
	lr.mu.Unlock()
}

func mergePercentiles(recs []*latRecorder) (uint64, uint64) {
	total := 0
	for _, r := range recs {
		total += len(r.samples)
	}
	if total == 0 {
		return 0, 0
	}
	all := make([]uint64, 0, total)
	for _, r := range recs {
		all = append(all, r.samples...)
	}
	slices.Sort(all)
	return pctSorted(all, 50, 100), pctSorted(all, 99, 100)
}

func pctSorted(sorted []uint64, num, den uint64) uint64 {
	n := uint64(len(sorted))
	if n == 0 {
		return 0
	}
	rank := (n*num + den - 1) / den
	if rank == 0 {
		return sorted[0]
	}
	if rank >= n {
		return sorted[n-1]
	}
	return sorted[rank-1]
}

type clientResult struct {
	snap   counterSnap
	wallMs uint64
	rps    uint64
	p50Us  uint64
	p99Us  uint64
}

type connReader struct {
	c   net.Conn
	rem []byte
}

func (r *connReader) Read(p []byte) (int, error) {
	if len(r.rem) > 0 {
		n := copy(p, r.rem)
		r.rem = r.rem[n:]
		if len(r.rem) == 0 {
			r.rem = nil
		}
		return n, nil
	}
	return r.c.Read(p)
}

// readHTTPHead reads until "\r\n\r\n" is seen. If peekFirst is true and no
// buffered bytes exist yet, it waits for the first byte on the stack before
// taking a 512-byte buffer from bufPool so idle connections retain no pooled buffer.
// Caller must return bp via putBuf(bp) once finished with buf.
func readHTTPHead(cr *connReader, peekFirst bool) (bp *[]byte, buf []byte, n int, hend int, err error) {
	var first [1]byte
	haveFirst := false
	if len(cr.rem) == 0 && peekFirst {
		rn, rerr := cr.c.Read(first[:])
		if rn == 0 {
			if rerr == nil {
				rerr = io.EOF
			}
			return nil, nil, 0, 0, rerr
		}
		haveFirst = true
		if rerr != nil {
			bp = getBuf()
			buf = *bp
			buf[0] = first[0]
			return bp, buf, 1, -1, rerr
		}
	}

	bp = getBuf()
	buf = *bp
	if haveFirst {
		buf[0] = first[0]
		n = 1
	} else if len(cr.rem) > 0 {
		if len(cr.rem) > maxHeaderBytes {
			putBuf(bp)
			return nil, nil, 0, -1, errors.New("header too large")
		}
		if len(cr.rem) > len(buf) {
			nb := make([]byte, max(len(buf)*2, len(cr.rem)))
			putBuf(bp)
			bp = nil
			buf = nb
		}
		n = copy(buf, cr.rem)
		cr.rem = nil
		if idx := bytes.Index(buf[:n], crlfCRLF); idx >= 0 {
			return bp, buf, n, idx + 4, nil
		}
	}

	for {
		if n == len(buf) {
			if len(buf) >= maxHeaderBytes {
				putBuf(bp)
				return nil, nil, 0, -1, errors.New("header too large")
			}
			newCap := min(len(buf)*2, maxHeaderBytes)
			nb := make([]byte, newCap)
			copy(nb, buf[:n])
			putBuf(bp)
			bp = nil
			buf = nb
		}
		rn, rerr := cr.c.Read(buf[n:])
		if rn > 0 {
			searchStart := max(n-3, 0)
			n += rn
			if idx := bytes.Index(buf[searchStart:n], crlfCRLF); idx >= 0 {
				return bp, buf, n, searchStart + idx + 4, nil
			}
		}
		if rerr != nil {
			return bp, buf, n, -1, rerr
		}
	}
}

func saveRem(cr *connReader, tail []byte) {
	if len(tail) == 0 {
		return
	}
	cp := make([]byte, len(tail))
	copy(cp, tail)
	cr.rem = cp
}

func parseGetPath(head []byte) []byte {
	if !bytes.HasPrefix(head, getPrefix) {
		return nil
	}
	rest := head[4:]
	for i, c := range rest {
		if c == ' ' {
			return rest[:i]
		}
		if c == '\r' || c == '\n' {
			return nil
		}
	}
	return nil
}

func parseUint64Bytes(b []byte) (uint64, bool) {
	if len(b) == 0 {
		return 0, false
	}
	var v uint64
	for _, c := range b {
		if c < '0' || c > '9' {
			return 0, false
		}
		d := uint64(c - '0')
		if v > (^(uint64(0))-d)/10 {
			return 0, false
		}
		v = v*10 + d
	}
	return v, true
}

func parseHeaderCI(head []byte, nameLower string) (string, bool) {
	nl := len(nameLower)
	i := bytes.IndexByte(head, '\n')
	if i < 0 {
		return "", false
	}
	i++
	for i < len(head) {
		end := bytes.IndexByte(head[i:], '\n')
		if end < 0 {
			break
		}
		line := head[i : i+end]
		i += end + 1
		if len(line) > 0 && line[len(line)-1] == '\r' {
			line = line[:len(line)-1]
		}
		if len(line) == 0 {
			break
		}
		col := bytes.IndexByte(line, ':')
		if col < 0 {
			continue
		}
		k := bytes.TrimSpace(line[:col])
		if len(k) == nl && asciiEqualFoldBytes(k, nameLower) {
			return string(bytes.TrimSpace(line[col+1:])), true
		}
	}
	return "", false
}

func asciiEqualFoldBytes(b []byte, lower string) bool {
	for i := range b {
		c := b[i]
		if c >= 'A' && c <= 'Z' {
			c += 'a' - 'A'
		}
		if c != lower[i] {
			return false
		}
	}
	return true
}

func bindShards(port uint16, shards uint64) ([]net.Listener, uint16, error) {
	lc := net.ListenConfig{}
	ctx := context.Background()
	lns := make([]net.Listener, 0, shards)

	addr0 := net.JoinHostPort(loopbackAddr(0), strconv.Itoa(int(port)))
	ln0, err := lc.Listen(ctx, "tcp4", addr0)
	if err != nil {
		return nil, 0, err
	}
	lns = append(lns, ln0)
	actualPort := uint16(ln0.Addr().(*net.TCPAddr).Port)
	portStr := strconv.Itoa(int(actualPort))

	for s := uint64(1); s < shards; s++ {
		addr := net.JoinHostPort(loopbackAddr(s), portStr)
		ln, err := lc.Listen(ctx, "tcp4", addr)
		if err != nil {
			for _, prev := range lns {
				_ = prev.Close()
			}
			return nil, 0, err
		}
		lns = append(lns, ln)
	}
	return lns, actualPort, nil
}

func emitReady(port uint16, shards uint64, readyFile string) error {
	line := fmt.Sprintf("READY port=%d shards=%d\n", port, shards)
	if readyFile != "" {
		dir := filepath.Dir(readyFile)
		if dir != "" && dir != "." {
			if err := os.MkdirAll(dir, 0o755); err != nil {
				return err
			}
		}
		tmp := fmt.Sprintf("%s.tmp.%d", readyFile, os.Getpid())
		if err := os.WriteFile(tmp, []byte(line), 0o644); err != nil {
			return err
		}
		if err := os.Rename(tmp, readyFile); err != nil {
			_ = os.Remove(tmp)
			return err
		}
	}
	_, err := io.WriteString(os.Stdout, line)
	return err
}

func isTransientAccept(err error) bool {
	return errors.Is(err, syscall.ECONNABORTED) ||
		errors.Is(err, syscall.EPROTO) ||
		errors.Is(err, syscall.ECONNRESET) ||
		errors.Is(err, syscall.EINVAL)
}

func isCloseWriteIgnorable(err error) bool {
	return errors.Is(err, syscall.EPIPE) ||
		errors.Is(err, syscall.ECONNRESET) ||
		errors.Is(err, io.EOF) ||
		errors.Is(err, net.ErrClosed)
}

func setTCPNoDelay(c net.Conn) {
	if tc, ok := c.(*net.TCPConn); ok {
		_ = tc.SetNoDelay(true)
	}
}

func sendStop(port uint16) {
	d := net.Dialer{Timeout: 5 * time.Second}
	c, err := d.Dial("tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(int(port))))
	if err != nil {
		return
	}
	defer c.Close()
	_, _ = c.Write(stopReqWire)
}

// --- HTTP server (goroutine-per-conn) ---

func runHTTPServerGoroutine(port uint16, shards uint64, mode string, target, delayMs uint64, retry503 bool, timeoutMs uint64, readyFile string) counterSnap {
	lns, actualPort, err := bindShards(port, shards)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: bind: %v\n", err)
		var c counters
		c.failed.Store(1)
		return c.snapshot()
	}

	var ctrs counters
	var cs connSet
	var seen seenSet
	preRel := (mode == "barrier" || mode == "active") && target == 0
	bar := newBarrier(&ctrs, preRel)

	stopCh := make(chan struct{})
	var stopOnce sync.Once
	triggerStop := func() {
		ctrs.stopped.Store(1)
		stopOnce.Do(func() {
			close(stopCh)
			for _, ln := range lns {
				_ = ln.Close()
			}
			cs.closeAll()
		})
	}

	var timer *time.Timer
	if timeoutMs > 0 {
		timer = time.AfterFunc(time.Duration(timeoutMs)*time.Millisecond, triggerStop)
		defer timer.Stop()
	}

	var readyWg sync.WaitGroup
	var acceptWg sync.WaitGroup
	var connWg sync.WaitGroup
	readyWg.Add(len(lns))
	acceptWg.Add(len(lns))

	for _, ln := range lns {
		go func(ln net.Listener) {
			defer acceptWg.Done()
			readyWg.Done()
			for {
				c, aerr := ln.Accept()
				if aerr != nil {
					if ctrs.isStopped() || errors.Is(aerr, net.ErrClosed) {
						return
					}
					if isTransientAccept(aerr) {
						continue
					}
					return
				}
				bucket, ok := cs.add(c)
				if !ok {
					_ = c.Close()
					return
				}
				connWg.Add(1)
				go func(c net.Conn, bucket uint64) {
					defer connWg.Done()
					defer func() {
						cs.remove(bucket, c)
						_ = c.Close()
					}()
					handleHTTPConnGoroutine(c, mode, target, delayMs, retry503, &ctrs, bar, &seen, stopCh, triggerStop)
				}(c, bucket)
			}
		}(ln)
	}

	readyWg.Wait()
	if err := emitReady(actualPort, shards, readyFile); err != nil {
		fmt.Fprintf(os.Stderr, "error: ready: %v\n", err)
		ctrs.failed.Add(1)
		triggerStop()
	}

	acceptWg.Wait()
	triggerStop()
	connWg.Wait()
	return ctrs.snapshot()
}

func handleHTTPConnGoroutine(
	c net.Conn,
	mode string,
	target, delayMs uint64,
	retry503 bool,
	ctrs *counters,
	bar *barrier,
	seen *seenSet,
	stopCh <-chan struct{},
	triggerStop func(),
) {
	setTCPNoDelay(c)
	cr := connReader{c: c}
	var localDone uint64
	defer func() {
		if localDone > 0 {
			ctrs.completed.Add(localDone)
		}
	}()

	isBarrierMode := mode == "barrier" || mode == "active"

	for {
		peekFirst := isBarrierMode && !ctrs.isReleased()
		bp, buf, n, hend, err := readHTTPHead(&cr, peekFirst)
		if err != nil {
			putBuf(bp)
			if errors.Is(err, io.EOF) && n == 0 {
				return
			}
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		path := parseGetPath(buf[:hend])
		isStop := bytes.Equal(path, stopPath)
		var wfID uint64
		var isWF bool
		if mode == "delay" && retry503 && bytes.HasPrefix(path, wfPrefix) {
			wfID, isWF = parseUint64Bytes(path[4:])
		}
		saveRem(&cr, buf[hend:n])
		putBuf(bp)
		bp = nil
		buf = nil

		if isStop {
			ctrs.stopped.Store(1)
			_, _ = c.Write(resp200Close)
			triggerStop()
			return
		}

		cur := ctrs.enter()

		switch mode {
		case "barrier":
			if cur >= target {
				bar.release()
			}
			if !ctrs.isReleased() {
				select {
				case <-bar.ch:
				case <-stopCh:
					ctrs.leave()
					return
				}
			}
			if ctrs.isStopped() {
				ctrs.leave()
				return
			}
			_, werr := c.Write(resp200Close)
			ctrs.leave()
			if werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localDone++
			return

		case "active":
			if target == 0 || cur >= target {
				bar.release()
			}
			if !ctrs.isReleased() {
				select {
				case <-bar.ch:
				case <-stopCh:
					ctrs.leave()
					return
				}
			}
			if ctrs.isStopped() {
				ctrs.leave()
				return
			}
			_, werr := c.Write(resp200KA)
			ctrs.leave()
			if werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localDone++
			continue

		case "reconnect":
			_, werr := c.Write(resp200Close)
			ctrs.leave()
			if werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localDone++
			return

		case "delay":
			resp := resp200Close
			if retry503 && isWF && wfID%10 == 0 && seen.markFirst(wfID) {
				resp = resp503Close
			}
			if delayMs > 0 {
				t := time.NewTimer(time.Duration(delayMs) * time.Millisecond)
				select {
				case <-t.C:
				case <-stopCh:
					t.Stop()
					ctrs.leave()
					return
				}
			}
			if ctrs.isStopped() {
				ctrs.leave()
				return
			}
			_, werr := c.Write(resp)
			ctrs.leave()
			if werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localDone++
			return
		}
	}
}

// --- HTTP server (net/http) ---

func runHTTPServerNetHTTP(port uint16, shards uint64, mode string, target, delayMs uint64, retry503 bool, timeoutMs uint64, readyFile string) counterSnap {
	lns, actualPort, err := bindShards(port, shards)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: bind: %v\n", err)
		var c counters
		c.failed.Store(1)
		return c.snapshot()
	}

	var ctrs counters
	var seen seenSet
	preRel := (mode == "barrier" || mode == "active") && target == 0
	bar := newBarrier(&ctrs, preRel)

	stopCh := make(chan struct{})
	srvs := make([]*http.Server, len(lns))
	var stopOnce sync.Once
	triggerStop := func() {
		ctrs.stopped.Store(1)
		stopOnce.Do(func() {
			close(stopCh)
			for _, s := range srvs {
				if s != nil {
					_ = s.Close()
				}
			}
		})
	}

	var timer *time.Timer
	if timeoutMs > 0 {
		timer = time.AfterFunc(time.Duration(timeoutMs)*time.Millisecond, triggerStop)
		defer timer.Stop()
	}

	var connWg sync.WaitGroup
	handler := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/__stop" {
			ctrs.stopped.Store(1)
			h := w.Header()
			h.Set("Content-Length", "2")
			h.Set("Connection", "close")
			w.WriteHeader(http.StatusOK)
			_, _ = w.Write(bodyOK)
			if f, ok := w.(http.Flusher); ok {
				f.Flush()
			}
			go triggerStop()
			return
		}

		cur := ctrs.enter()
		defer ctrs.leave()

		switch mode {
		case "barrier":
			if cur >= target {
				bar.release()
			}
			if !ctrs.isReleased() {
				select {
				case <-bar.ch:
				case <-stopCh:
					return
				case <-r.Context().Done():
					if !ctrs.isStopped() {
						ctrs.failed.Add(1)
					}
					return
				}
			}
			if ctrs.isStopped() {
				return
			}
			h := w.Header()
			h.Set("Content-Length", "2")
			h.Set("Connection", "close")
			w.WriteHeader(http.StatusOK)
			if _, werr := w.Write(bodyOK); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			ctrs.completed.Add(1)

		case "active":
			if target == 0 || cur >= target {
				bar.release()
			}
			if !ctrs.isReleased() {
				select {
				case <-bar.ch:
				case <-stopCh:
					return
				case <-r.Context().Done():
					if !ctrs.isStopped() {
						ctrs.failed.Add(1)
					}
					return
				}
			}
			if ctrs.isStopped() {
				return
			}
			h := w.Header()
			h.Set("Content-Length", "2")
			h.Set("Connection", "keep-alive")
			w.WriteHeader(http.StatusOK)
			if _, werr := w.Write(bodyOK); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			ctrs.completed.Add(1)

		case "reconnect":
			h := w.Header()
			h.Set("Content-Length", "2")
			h.Set("Connection", "close")
			w.WriteHeader(http.StatusOK)
			if _, werr := w.Write(bodyOK); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			ctrs.completed.Add(1)

		case "delay":
			status := http.StatusOK
			body := bodyOK
			clen := "2"
			if retry503 && strings.HasPrefix(r.URL.Path, "/wf/") {
				if id, perr := strconv.ParseUint(r.URL.Path[4:], 10, 64); perr == nil && id%10 == 0 && seen.markFirst(id) {
					status = http.StatusServiceUnavailable
					body = bodyRetry
					clen = "5"
				}
			}
			if delayMs > 0 {
				t := time.NewTimer(time.Duration(delayMs) * time.Millisecond)
				select {
				case <-t.C:
				case <-stopCh:
					t.Stop()
					return
				case <-r.Context().Done():
					t.Stop()
					if !ctrs.isStopped() {
						ctrs.failed.Add(1)
					}
					return
				}
			}
			if ctrs.isStopped() {
				return
			}
			h := w.Header()
			h.Set("Content-Length", clen)
			h.Set("Connection", "close")
			w.WriteHeader(status)
			if _, werr := w.Write(body); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			ctrs.completed.Add(1)
		}
	})

	connState := func(_ net.Conn, st http.ConnState) {
		switch st {
		case http.StateNew:
			connWg.Add(1)
		case http.StateHijacked, http.StateClosed:
			connWg.Done()
		}
	}

	for i := range lns {
		srvs[i] = &http.Server{
			Handler:      handler,
			ConnState:    connState,
			TLSNextProto: make(map[string]func(*http.Server, *tls.Conn, http.Handler)),
		}
		srvs[i].SetKeepAlivesEnabled(mode == "active")
	}

	var readyWg sync.WaitGroup
	var serveWg sync.WaitGroup
	readyWg.Add(len(lns))
	serveWg.Add(len(lns))

	for i, ln := range lns {
		srv := srvs[i]
		go func(srv *http.Server, ln net.Listener) {
			defer serveWg.Done()
			readyWg.Done()
			_ = srv.Serve(ln)
		}(srv, ln)
	}

	readyWg.Wait()
	if err := emitReady(actualPort, shards, readyFile); err != nil {
		fmt.Fprintf(os.Stderr, "error: ready: %v\n", err)
		ctrs.failed.Add(1)
		triggerStop()
	}

	serveWg.Wait()
	triggerStop()
	connWg.Wait()
	return ctrs.snapshot()
}

// --- HTTP client (goroutine-per-conn) ---

func readHTTPResponseOK(cr *connReader, peekFirst bool) bool {
	bp, buf, n, hend, err := readHTTPHead(cr, peekFirst)
	if err != nil {
		putBuf(bp)
		return false
	}
	head := buf[:hend]
	if hend < 12 || !bytes.HasPrefix(head, http1Prefix) ||
		head[8] != ' ' || head[9] != '2' || head[10] != '0' || head[11] != '0' ||
		(hend > 12 && head[12] != ' ' && head[12] != '\r') {
		putBuf(bp)
		return false
	}
	if cl, ok := parseHeaderCI(head, "content-length"); ok && cl != "2" {
		putBuf(bp)
		return false
	}
	if _, ok := parseHeaderCI(head, "transfer-encoding"); ok {
		putBuf(bp)
		return false
	}
	need := hend + 2
	for n < need {
		if need > len(buf) {
			nb := make([]byte, need)
			copy(nb, buf[:n])
			putBuf(bp)
			bp = nil
			buf = nb
		}
		rn, rerr := cr.c.Read(buf[n:])
		if rn > 0 {
			n += rn
			if n >= need {
				break
			}
		}
		if rerr != nil {
			putBuf(bp)
			return false
		}
	}
	ok := buf[hend] == 'o' && buf[hend+1] == 'k'
	if ok && n > need {
		saveRem(cr, buf[need:n])
	}
	putBuf(bp)
	return ok
}

func runHTTPClientGoroutine(port uint16, shards uint64, mode string, target, total, rounds, timeoutMs uint64) clientResult {
	var ctrs counters
	ka := mode == "active"
	connHdr := "close"
	if ka {
		connHdr = "keep-alive"
	}

	ctx := context.Background()
	var cancel context.CancelFunc
	var deadline time.Time
	if timeoutMs > 0 {
		deadline = time.Now().Add(time.Duration(timeoutMs) * time.Millisecond)
		ctx, cancel = context.WithDeadline(ctx, deadline)
		defer cancel()
	}
	dialer := net.Dialer{KeepAlive: -1}
	recs := make([]*latRecorder, shards)

	t0 := time.Now()
	var shardWg sync.WaitGroup
	for s := uint64(0); s < shards; s++ {
		sc := shardShare(target, shards, s)
		st := shardShare(total, shards, s)
		latTotal := st
		if ka {
			latTotal = st * rounds
		}
		rec := newLatRecorder(latTotal)
		recs[s] = rec
		if sc == 0 || st == 0 {
			continue
		}
		host := loopbackAddr(s)
		addr := net.JoinHostPort(host, strconv.Itoa(int(port)))
		reqWire := []byte(fmt.Sprintf("GET /b HTTP/1.1\r\nHost: %s\r\nConnection: %s\r\n\r\n", host, connHdr))

		shardWg.Add(1)
		go func(s, sc, st uint64, addr string, reqWire []byte, rec *latRecorder) {
			defer shardWg.Done()
			var wg sync.WaitGroup
			var nextIdx atomic.Uint64
			wg.Add(int(sc))
			for w := uint64(0); w < sc; w++ {
				go func(w uint64) {
					defer wg.Done()
					var localCK, localDone, localFail uint64
					defer func() {
						if localCK != 0 {
							ctrs.checksum.Add(localCK)
						}
						if localDone != 0 {
							ctrs.completed.Add(localDone)
						}
						if localFail != 0 {
							ctrs.failed.Add(localFail)
						}
					}()

					if ka {
						gid := s + w*shards
						c, err := dialer.DialContext(ctx, "tcp4", addr)
						if err != nil {
							localFail++
							return
						}
						ctrs.enter()
						defer func() {
							ctrs.leave()
							_ = c.Close()
						}()
						setTCPNoDelay(c)
						if !deadline.IsZero() {
							_ = c.SetDeadline(deadline)
						}
						cr := connReader{c: c}
						for rLeft := rounds; rLeft >= 1; rLeft-- {
							reqStart := time.Now()
							if _, werr := c.Write(reqWire); werr != nil {
								localFail++
								return
							}
							if !readHTTPResponseOK(&cr, rLeft == rounds) {
								localFail++
								return
							}
							rec.record(time.Since(reqStart))
							localDone++
							localCK += checksumTag(gid, rLeft)
						}
						return
					}

					if mode == "reconnect" && st > sc {
						for {
							i := nextIdx.Add(1) - 1
							if i >= st {
								return
							}
							gid := s + i*shards
							reqStart := time.Now()
							c, err := dialer.DialContext(ctx, "tcp4", addr)
							if err != nil {
								localFail++
								continue
							}
							ctrs.enter()
							setTCPNoDelay(c)
							if !deadline.IsZero() {
								_ = c.SetDeadline(deadline)
							}
							cr := connReader{c: c}
							_, werr := c.Write(reqWire)
							ok := werr == nil && readHTTPResponseOK(&cr, false)
							ctrs.leave()
							_ = c.Close()
							if !ok {
								localFail++
								continue
							}
							rec.record(time.Since(reqStart))
							localDone++
							localCK += checksumTag(gid, 1)
						}
					}

					if w >= st {
						return
					}
					gid := s + w*shards
					reqStart := time.Now()
					c, err := dialer.DialContext(ctx, "tcp4", addr)
					if err != nil {
						localFail++
						return
					}
					ctrs.enter()
					defer func() {
						ctrs.leave()
						_ = c.Close()
					}()
					setTCPNoDelay(c)
					if !deadline.IsZero() {
						_ = c.SetDeadline(deadline)
					}
					cr := connReader{c: c}
					if _, werr := c.Write(reqWire); werr != nil {
						localFail++
						return
					}
					if !readHTTPResponseOK(&cr, mode == "barrier") {
						localFail++
						return
					}
					rec.record(time.Since(reqStart))
					localDone++
					localCK += checksumTag(gid, 1)
				}(w)
			}
			wg.Wait()
		}(s, sc, st, addr, reqWire, rec)
	}
	shardWg.Wait()

	return finishClientResult(t0, &ctrs, recs)
}

// --- HTTP client (net/http) ---

func readExactOK(r io.Reader) bool {
	var buf [3]byte
	total := 0
	for total < len(buf) {
		n, err := r.Read(buf[total:])
		total += n
		if err == io.EOF {
			break
		}
		if err != nil {
			return false
		}
	}
	return total == 2 && buf[0] == 'o' && buf[1] == 'k'
}

func runHTTPClientNetHTTP(port uint16, shards uint64, mode string, target, total, rounds, timeoutMs uint64) clientResult {
	var ctrs counters
	ka := mode == "active"

	ctx := context.Background()
	var cancel context.CancelFunc
	if timeoutMs > 0 {
		ctx, cancel = context.WithTimeout(ctx, time.Duration(timeoutMs)*time.Millisecond)
		defer cancel()
	}

	maxPerHost := int(shardShare(target, shards, 0)) + 16
	if maxPerHost < 64 {
		maxPerHost = 64
	}
	maxIdlePerHost := -1
	if ka {
		maxIdlePerHost = maxPerHost
	}
	tr := &http.Transport{
		DialContext:         (&net.Dialer{KeepAlive: -1}).DialContext,
		MaxIdleConns:        0,
		MaxIdleConnsPerHost: maxIdlePerHost,
		MaxConnsPerHost:     0,
		DisableKeepAlives:   !ka,
		DisableCompression:  true,
		ForceAttemptHTTP2:   false,
		TLSNextProto:        make(map[string]func(string, *tls.Conn) http.RoundTripper),
	}
	defer tr.CloseIdleConnections()
	client := &http.Client{Transport: tr}

	recs := make([]*latRecorder, shards)
	t0 := time.Now()
	var shardWg sync.WaitGroup
	for s := uint64(0); s < shards; s++ {
		sc := shardShare(target, shards, s)
		st := shardShare(total, shards, s)
		latTotal := st
		if ka {
			latTotal = st * rounds
		}
		rec := newLatRecorder(latTotal)
		recs[s] = rec
		if sc == 0 || st == 0 {
			continue
		}
		urlStr := fmt.Sprintf("http://%s:%d/b", loopbackAddr(s), port)

		shardWg.Add(1)
		go func(s, sc, st uint64, urlStr string, rec *latRecorder) {
			defer shardWg.Done()
			var wg sync.WaitGroup
			var nextIdx atomic.Uint64
			wg.Add(int(sc))
			for w := uint64(0); w < sc; w++ {
				go func(w uint64) {
					defer wg.Done()
					var localCK, localDone, localFail uint64
					defer func() {
						if localCK != 0 {
							ctrs.checksum.Add(localCK)
						}
						if localDone != 0 {
							ctrs.completed.Add(localDone)
						}
						if localFail != 0 {
							ctrs.failed.Add(localFail)
						}
					}()

					doOne := func() bool {
						req, err := http.NewRequestWithContext(ctx, http.MethodGet, urlStr, nil)
						if err != nil {
							return false
						}
						req.Close = !ka
						resp, err := client.Do(req)
						if err != nil {
							return false
						}
						ok := resp.StatusCode == http.StatusOK && readExactOK(resp.Body)
						_ = resp.Body.Close()
						return ok
					}

					if ka {
						gid := s + w*shards
						ctrs.enter()
						defer ctrs.leave()
						for rLeft := rounds; rLeft >= 1; rLeft-- {
							reqStart := time.Now()
							if !doOne() {
								localFail++
								return
							}
							rec.record(time.Since(reqStart))
							localDone++
							localCK += checksumTag(gid, rLeft)
						}
						return
					}

					if mode == "reconnect" && st > sc {
						for {
							i := nextIdx.Add(1) - 1
							if i >= st {
								return
							}
							gid := s + i*shards
							ctrs.enter()
							reqStart := time.Now()
							ok := doOne()
							ctrs.leave()
							if !ok {
								localFail++
								continue
							}
							rec.record(time.Since(reqStart))
							localDone++
							localCK += checksumTag(gid, 1)
						}
					}

					if w >= st {
						return
					}
					gid := s + w*shards
					ctrs.enter()
					reqStart := time.Now()
					ok := doOne()
					ctrs.leave()
					if !ok {
						localFail++
						return
					}
					rec.record(time.Since(reqStart))
					localDone++
					localCK += checksumTag(gid, 1)
				}(w)
			}
			wg.Wait()
		}(s, sc, st, urlStr, rec)
	}
	shardWg.Wait()

	return finishClientResult(t0, &ctrs, recs)
}

func finishClientResult(t0 time.Time, ctrs *counters, recs []*latRecorder) clientResult {
	wallNs := uint64(0)
	if dt := time.Since(t0); dt > 0 {
		wallNs = uint64(dt.Nanoseconds())
	}
	if wallNs == 0 {
		wallNs = 1
	}
	snap := ctrs.snapshot()
	p50, p99 := mergePercentiles(recs)
	return clientResult{
		snap:   snap,
		wallMs: wallNs / 1_000_000,
		rps:    uint64(float64(snap.completed) * 1e9 / float64(wallNs)),
		p50Us:  p50,
		p99Us:  p99,
	}
}

// --- WebSocket server (goroutine-per-conn) ---

func runWSServer(port uint16, shards, target, timeoutMs uint64, readyFile string) counterSnap {
	lns, actualPort, err := bindShards(port, shards)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: bind: %v\n", err)
		var c counters
		c.failed.Store(1)
		return c.snapshot()
	}

	var ctrs counters
	var cs connSet
	if target == 0 {
		ctrs.released.Store(1)
	}

	var stopOnce sync.Once
	triggerStop := func() {
		ctrs.stopped.Store(1)
		stopOnce.Do(func() {
			for _, ln := range lns {
				_ = ln.Close()
			}
			cs.closeAll()
		})
	}

	var timer *time.Timer
	if timeoutMs > 0 {
		timer = time.AfterFunc(time.Duration(timeoutMs)*time.Millisecond, triggerStop)
		defer timer.Stop()
	}

	var readyWg sync.WaitGroup
	var acceptWg sync.WaitGroup
	var connWg sync.WaitGroup
	readyWg.Add(len(lns))
	acceptWg.Add(len(lns))

	for _, ln := range lns {
		go func(ln net.Listener) {
			defer acceptWg.Done()
			readyWg.Done()
			for {
				c, aerr := ln.Accept()
				if aerr != nil {
					if ctrs.isStopped() || errors.Is(aerr, net.ErrClosed) {
						return
					}
					if isTransientAccept(aerr) {
						continue
					}
					return
				}
				bucket, ok := cs.add(c)
				if !ok {
					_ = c.Close()
					return
				}
				connWg.Add(1)
				go func(c net.Conn, bucket uint64) {
					defer connWg.Done()
					defer func() {
						cs.remove(bucket, c)
						_ = c.Close()
					}()
					handleWSConnServer(c, target, &ctrs, triggerStop)
				}(c, bucket)
			}
		}(ln)
	}

	readyWg.Wait()
	if err := emitReady(actualPort, shards, readyFile); err != nil {
		fmt.Fprintf(os.Stderr, "error: ready: %v\n", err)
		ctrs.failed.Add(1)
		triggerStop()
	}

	acceptWg.Wait()
	triggerStop()
	connWg.Wait()
	return ctrs.snapshot()
}

func writeWSServerFrame(c net.Conn, opcode byte, payload []byte) error {
	plen := len(payload)
	if plen <= 125 {
		var frame [2 + 125]byte
		frame[0] = 0x80 | opcode
		frame[1] = byte(plen)
		copy(frame[2:], payload)
		_, err := c.Write(frame[:2+plen])
		return err
	}
	var hdr [10]byte
	hdr[0] = 0x80 | opcode
	hlen := 0
	if plen <= 65535 {
		hdr[1] = 126
		binary.BigEndian.PutUint16(hdr[2:4], uint16(plen))
		hlen = 4
	} else {
		hdr[1] = 127
		binary.BigEndian.PutUint64(hdr[2:10], uint64(plen))
		hlen = 10
	}
	if _, err := c.Write(hdr[:hlen]); err != nil {
		return err
	}
	_, err := c.Write(payload)
	return err
}

func writeWSClientFrame(c net.Conn, opcode byte, mask [4]byte, payload []byte) error {
	plen := len(payload)
	if plen <= 125 {
		var frame [2 + 4 + 125]byte
		frame[0] = 0x80 | opcode
		frame[1] = 0x80 | byte(plen)
		copy(frame[2:6], mask[:])
		for i, b := range payload {
			frame[6+i] = b ^ mask[i&3]
		}
		_, err := c.Write(frame[:6+plen])
		return err
	}
	buf := make([]byte, 10+4+plen)
	buf[0] = 0x80 | opcode
	off := 0
	if plen <= 65535 {
		buf[1] = 0x80 | 126
		binary.BigEndian.PutUint16(buf[2:4], uint16(plen))
		off = 4
	} else {
		buf[1] = 0x80 | 127
		binary.BigEndian.PutUint64(buf[2:10], uint64(plen))
		off = 10
	}
	copy(buf[off:off+4], mask[:])
	off += 4
	for i, b := range payload {
		buf[off+i] = b ^ mask[i&3]
	}
	_, err := c.Write(buf[:off+plen])
	return err
}

func handleWSConnServer(c net.Conn, target uint64, ctrs *counters, triggerStop func()) {
	setTCPNoDelay(c)
	cr := connReader{c: c}

	bp, buf, n, hend, err := readHTTPHead(&cr, !ctrs.isReleased())
	if err != nil {
		putBuf(bp)
		if errors.Is(err, io.EOF) && n == 0 {
			return
		}
		if !ctrs.isStopped() {
			ctrs.failed.Add(1)
		}
		return
	}
	path := parseGetPath(buf[:hend])
	if bytes.Equal(path, stopPath) {
		putBuf(bp)
		ctrs.stopped.Store(1)
		_, _ = c.Write(resp200Close)
		triggerStop()
		return
	}
	key, hasKey := parseHeaderCI(buf[:hend], "sec-websocket-key")
	saveRem(&cr, buf[hend:n])
	putBuf(bp)
	if !hasKey || key == "" {
		ctrs.failed.Add(1)
		return
	}

	accept := computeWSAccept(key)
	var replyBuf [160]byte
	reply := replyBuf[:0]
	reply = append(reply, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "...)
	reply = append(reply, accept...)
	reply = append(reply, "\r\n\r\n"...)

	cur := ctrs.enter()
	defer ctrs.leave()
	if target == 0 || cur >= target {
		ctrs.released.Store(1)
	}
	if _, werr := c.Write(reply); werr != nil {
		if !ctrs.isStopped() {
			ctrs.failed.Add(1)
		}
		return
	}

	var localFrames uint64
	defer func() {
		if localFrames > 0 {
			ctrs.framesOK.Add(localFrames)
		}
	}()

	var hdr [14]byte
	var smallPayload [128]byte
	for {
		if _, err := io.ReadFull(&cr, hdr[:2]); err != nil {
			if errors.Is(err, io.EOF) {
				ctrs.completed.Add(1)
				return
			}
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		opcode := hdr[0] & 0x0f
		masked := hdr[1]&0x80 != 0
		plen7 := hdr[1] & 0x7f
		if !masked {
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		var plen uint64
		switch plen7 {
		case 126:
			if _, err := io.ReadFull(&cr, hdr[2:4]); err != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			plen = uint64(binary.BigEndian.Uint16(hdr[2:4]))
		case 127:
			if _, err := io.ReadFull(&cr, hdr[2:10]); err != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			if hdr[2]&0x80 != 0 {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			plen = binary.BigEndian.Uint64(hdr[2:10])
		default:
			plen = uint64(plen7)
		}
		if plen > maxWSFrameSize {
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		var mask [4]byte
		if _, err := io.ReadFull(&cr, mask[:]); err != nil {
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		var payload []byte
		if plen <= uint64(len(smallPayload)) {
			payload = smallPayload[:plen]
		} else {
			payload = make([]byte, plen)
		}
		if plen > 0 {
			if _, err := io.ReadFull(&cr, payload); err != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			for i := range payload {
				payload[i] ^= mask[i&3]
			}
		}

		switch opcode {
		case 8:
			if _, werr := c.Write(wsCloseEmpty); werr != nil && !isCloseWriteIgnorable(werr) && !ctrs.isStopped() {
				ctrs.failed.Add(1)
				return
			}
			ctrs.completed.Add(1)
			return
		case 9:
			if werr := writeWSServerFrame(c, 10, payload); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localFrames++
		case 1, 2:
			if werr := writeWSServerFrame(c, opcode, payload); werr != nil {
				if !ctrs.isStopped() {
					ctrs.failed.Add(1)
				}
				return
			}
			localFrames++
		case 10:
			// Ignore unsolicited pong frames.
		default:
			if !ctrs.isStopped() {
				ctrs.failed.Add(1)
			}
			return
		}
		payload = nil
	}
}

// --- WebSocket client (goroutine-per-conn) ---

func runWSClient(port uint16, shards, target, rounds, timeoutMs uint64) clientResult {
	var ctrs counters
	bar := newBarrier(&ctrs, target == 0)

	ctx := context.Background()
	var cancel context.CancelFunc
	var deadline time.Time
	if timeoutMs > 0 {
		deadline = time.Now().Add(time.Duration(timeoutMs) * time.Millisecond)
		ctx, cancel = context.WithDeadline(ctx, deadline)
		defer cancel()
	}
	dialer := net.Dialer{KeepAlive: -1}
	recs := make([]*latRecorder, shards)

	t0 := time.Now()
	var shardWg sync.WaitGroup
	for s := uint64(0); s < shards; s++ {
		sc := shardShare(target, shards, s)
		rec := newLatRecorder(sc * rounds)
		recs[s] = rec
		if sc == 0 {
			continue
		}
		host := loopbackAddr(s)
		addr := net.JoinHostPort(host, strconv.Itoa(int(port)))

		shardWg.Add(1)
		go func(s, sc uint64, host, addr string, rec *latRecorder) {
			defer shardWg.Done()
			var wg sync.WaitGroup
			wg.Add(int(sc))
			for i := uint64(0); i < sc; i++ {
				gid := s + i*shards
				go func(gid uint64) {
					defer wg.Done()
					runWSClientConn(ctx, &dialer, host, addr, gid, target, rounds, deadline, &ctrs, bar, rec)
				}(gid)
			}
			wg.Wait()
		}(s, sc, host, addr, rec)
	}
	shardWg.Wait()

	return finishClientResult(t0, &ctrs, recs)
}

func runWSClientConn(
	ctx context.Context,
	dialer *net.Dialer,
	host, addr string,
	gid, target, rounds uint64,
	deadline time.Time,
	ctrs *counters,
	bar *barrier,
	rec *latRecorder,
) {
	c, err := dialer.DialContext(ctx, "tcp4", addr)
	if err != nil {
		ctrs.failed.Add(1)
		return
	}
	defer c.Close()
	setTCPNoDelay(c)
	if !deadline.IsZero() {
		_ = c.SetDeadline(deadline)
	}

	nonce := wsNonceFor(gid)
	var keyBuf [24]byte
	base64.StdEncoding.Encode(keyBuf[:], nonce[:])
	expectedAccept := computeWSAccept(string(keyBuf[:]))

	var reqBuf [256]byte
	req := reqBuf[:0]
	req = append(req, "GET /ws HTTP/1.1\r\nHost: "...)
	req = append(req, host...)
	req = append(req, "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "...)
	req = append(req, keyBuf[:]...)
	req = append(req, "\r\nSec-WebSocket-Version: 13\r\n\r\n"...)

	if _, werr := c.Write(req); werr != nil {
		ctrs.failed.Add(1)
		return
	}

	cr := connReader{c: c}
	bp, buf, n, hend, err := readHTTPHead(&cr, false)
	if err != nil {
		putBuf(bp)
		ctrs.failed.Add(1)
		return
	}
	head := buf[:hend]
	statusOK := hend >= 12 && bytes.HasPrefix(head, http1Prefix) &&
		head[8] == ' ' && head[9] == '1' && head[10] == '0' && head[11] == '1' &&
		(hend == 12 || head[12] == ' ' || head[12] == '\r')
	accept, hasAccept := parseHeaderCI(head, "sec-websocket-accept")
	saveRem(&cr, buf[hend:n])
	putBuf(bp)
	bp = nil
	buf = nil

	if !statusOK || !hasAccept || accept != expectedAccept {
		ctrs.failed.Add(1)
		return
	}

	cur := ctrs.enter()
	defer ctrs.leave()
	if cur >= target {
		bar.release()
	}
	if !ctrs.isReleased() {
		select {
		case <-bar.ch:
		case <-ctx.Done():
			ctrs.failed.Add(1)
			return
		}
	}

	closeCode := [2]byte{0x03, 0xe8}
	if rounds == 0 {
		if err := writeWSClientFrame(c, 8, wsMaskFor(gid, 0), closeCode[:]); err != nil {
			ctrs.failed.Add(1)
			return
		}
		ctrs.checksum.Add(checksumTag(gid, 0))
		ctrs.completed.Add(1)
		return
	}

	var localCK, localFrames uint64
	defer func() {
		if localCK != 0 {
			ctrs.checksum.Add(localCK)
		}
		if localFrames != 0 {
			ctrs.framesOK.Add(localFrames)
		}
	}()

	var msgBuf [64]byte
	var hdr [10]byte
	var rxBuf [128]byte

	for r := uint64(1); r <= rounds; r++ {
		msg := msgBuf[:0]
		msg = append(msg, "p-"...)
		msg = strconv.AppendUint(msg, gid, 10)
		msg = append(msg, '-')
		msg = strconv.AppendUint(msg, r, 10)

		msgStart := time.Now()
		if err := writeWSClientFrame(c, 1, wsMaskFor(gid, r), msg); err != nil {
			ctrs.failed.Add(1)
			return
		}

		for {
			if _, err := io.ReadFull(&cr, hdr[:2]); err != nil {
				ctrs.failed.Add(1)
				return
			}
			opcode := hdr[0] & 0x0f
			masked := hdr[1]&0x80 != 0
			plen7 := hdr[1] & 0x7f
			if masked {
				ctrs.failed.Add(1)
				return
			}
			var plen uint64
			switch plen7 {
			case 126:
				if _, err := io.ReadFull(&cr, hdr[2:4]); err != nil {
					ctrs.failed.Add(1)
					return
				}
				plen = uint64(binary.BigEndian.Uint16(hdr[2:4]))
			case 127:
				if _, err := io.ReadFull(&cr, hdr[2:10]); err != nil {
					ctrs.failed.Add(1)
					return
				}
				if hdr[2]&0x80 != 0 {
					ctrs.failed.Add(1)
					return
				}
				plen = binary.BigEndian.Uint64(hdr[2:10])
			default:
				plen = uint64(plen7)
			}
			if plen > maxWSFrameSize {
				ctrs.failed.Add(1)
				return
			}
			var payload []byte
			if plen <= uint64(len(rxBuf)) {
				payload = rxBuf[:plen]
			} else {
				payload = make([]byte, plen)
			}
			if plen > 0 {
				if _, err := io.ReadFull(&cr, payload); err != nil {
					ctrs.failed.Add(1)
					return
				}
			}
			if opcode == 9 {
				if err := writeWSClientFrame(c, 10, wsMaskFor(gid, r+rounds+2), payload); err != nil {
					ctrs.failed.Add(1)
					return
				}
				continue
			}
			if opcode != 1 || !bytes.Equal(payload, msg) {
				ctrs.failed.Add(1)
				return
			}
			break
		}

		rec.record(time.Since(msgStart))
		localFrames++
		localCK += checksumTag(gid, r)
	}

	if err := writeWSClientFrame(c, 8, wsMaskFor(gid, rounds+1), closeCode[:]); err != nil {
		ctrs.failed.Add(1)
		return
	}
	ctrs.completed.Add(1)
}

// --- Linux telemetry ---

func readVmHWMKiB() uint64 {
	raw, err := os.ReadFile("/proc/self/status")
	if err != nil {
		return 0
	}
	for len(raw) > 0 {
		var line []byte
		if nl := bytes.IndexByte(raw, '\n'); nl >= 0 {
			line = raw[:nl]
			raw = raw[nl+1:]
		} else {
			line = raw
			raw = nil
		}
		if bytes.HasPrefix(line, []byte("VmHWM:")) {
			rest := bytes.TrimSpace(line[len("VmHWM:"):])
			if sp := bytes.IndexAny(rest, " \t"); sp >= 0 {
				rest = rest[:sp]
			}
			if v, ok := parseUint64Bytes(rest); ok {
				return v
			}
			return 0
		}
	}
	return 0
}

func readCPUMs() uint64 {
	raw, err := os.ReadFile("/proc/self/stat")
	if err != nil {
		return 0
	}
	idx := bytes.LastIndex(raw, []byte(") "))
	if idx < 0 {
		return 0
	}
	fields := bytes.Split(raw[idx+2:], []byte(" "))
	if len(fields) <= 12 {
		return 0
	}
	utime, ok1 := parseUint64Bytes(bytes.TrimSpace(fields[11]))
	stime, ok2 := parseUint64Bytes(bytes.TrimSpace(fields[12]))
	if !ok1 || !ok2 {
		return 0
	}
	return (utime + stime) * 10
}
