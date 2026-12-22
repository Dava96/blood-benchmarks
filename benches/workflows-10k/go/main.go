package main

/*
#cgo LDFLAGS: -lsqlite3
#include <sqlite3.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    sqlite3 *db;
    sqlite3_stmt *ins_wf;
    sqlite3_stmt *ins_audit;
    sqlite3_stmt *upd_done;
    sqlite3_stmt *upd_cancel;
    sqlite3_stmt *upd_fail;
} sq_store;

static char *dup_err(const char *msg) {
    if (!msg) return NULL;
    size_t n = strlen(msg) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, msg, n);
    return p;
}

static void sq_close(sq_store *s) {
    if (!s) return;
    if (s->ins_wf) sqlite3_finalize(s->ins_wf);
    if (s->ins_audit) sqlite3_finalize(s->ins_audit);
    if (s->upd_done) sqlite3_finalize(s->upd_done);
    if (s->upd_cancel) sqlite3_finalize(s->upd_cancel);
    if (s->upd_fail) sqlite3_finalize(s->upd_fail);
    if (s->db) sqlite3_close(s->db);
    free(s);
}

static sq_store *sq_open(char **err_out) {
    *err_out = NULL;
    sq_store *s = (sq_store *)calloc(1, sizeof(sq_store));
    if (!s) {
        *err_out = dup_err("out of memory");
        return NULL;
    }
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
    if (sqlite3_open_v2(":memory:", &s->db, flags, NULL) != SQLITE_OK) {
        *err_out = dup_err(s->db ? sqlite3_errmsg(s->db) : "sqlite3_open_v2 failed");
        sq_close(s);
        return NULL;
    }
    char *errmsg = NULL;
    const char *schema =
        "CREATE TABLE wf(id INTEGER PRIMARY KEY, state TEXT NOT NULL);"
        "CREATE TABLE audit(id INTEGER PRIMARY KEY, note TEXT NOT NULL);";
    if (sqlite3_exec(s->db, schema, NULL, NULL, &errmsg) != SQLITE_OK) {
        *err_out = dup_err(errmsg ? errmsg : "schema creation failed");
        sqlite3_free(errmsg);
        sq_close(s);
        return NULL;
    }
    const char *sqls[5] = {
        "INSERT INTO wf(id, state) VALUES (?, 'started')",
        "INSERT INTO audit(id, note) VALUES (?, 'even')",
        "UPDATE wf SET state='done' WHERE id=?",
        "UPDATE wf SET state='cancelled' WHERE id=?",
        "UPDATE wf SET state='failed' WHERE id=?"
    };
    sqlite3_stmt **stmts[5] = {
        &s->ins_wf, &s->ins_audit, &s->upd_done, &s->upd_cancel, &s->upd_fail
    };
    for (int i = 0; i < 5; i++) {
        if (sqlite3_prepare_v2(s->db, sqls[i], -1, stmts[i], NULL) != SQLITE_OK) {
            *err_out = dup_err(sqlite3_errmsg(s->db));
            sq_close(s);
            return NULL;
        }
    }
    return s;
}

static int sq_exec(sqlite3_stmt *st, int64_t id) {
    int rc = sqlite3_bind_int64(st, 1, id);
    if (rc != SQLITE_OK) {
        return (rc == SQLITE_DONE) ? SQLITE_ERROR : rc;
    }
    rc = sqlite3_step(st);
    int rrc = sqlite3_reset(st);
    if (rc != SQLITE_DONE) {
        return rc;
    }
    if (rrc != SQLITE_OK) {
        return (rrc == SQLITE_DONE) ? SQLITE_ERROR : rrc;
    }
    return rc;
}

static int sq_insert_started(sq_store *s, int64_t id) { return sq_exec(s->ins_wf, id); }
static int sq_insert_audit(sq_store *s, int64_t id) { return sq_exec(s->ins_audit, id); }
static int sq_update_done(sq_store *s, int64_t id) { return sq_exec(s->upd_done, id); }
static int sq_update_cancel(sq_store *s, int64_t id) { return sq_exec(s->upd_cancel, id); }
static int sq_update_fail(sq_store *s, int64_t id) { return sq_exec(s->upd_fail, id); }
*/
import "C"

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unsafe"
)

const (
	stateStarted   uint8 = 1
	stateDone      uint8 = 2
	stateCancelled uint8 = 3
	stateFailed    uint8 = 4

	maxShards  = 254
	maxRxBytes = 65536
)

func mix64(x uint64) uint64 {
	z := x + 0x9e3779b97f4a7c15
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func readProcRSSKiB() (vmRSS, vmHWM uint64) {
	data, err := os.ReadFile("/proc/self/status")
	if err != nil {
		return 0, 0
	}
	found := 0
	for len(data) > 0 && found < 2 {
		nl := bytes.IndexByte(data, '\n')
		var line []byte
		if nl >= 0 {
			line = data[:nl]
			data = data[nl+1:]
		} else {
			line = data
			data = nil
		}
		if bytes.HasPrefix(line, []byte("VmRSS:")) {
			vmRSS = parseKiBField(line[6:])
			found++
		} else if bytes.HasPrefix(line, []byte("VmHWM:")) {
			vmHWM = parseKiBField(line[6:])
			found++
		}
	}
	return vmRSS, vmHWM
}

func parseKiBField(b []byte) uint64 {
	i := 0
	for i < len(b) && (b[i] == ' ' || b[i] == '\t') {
		i++
	}
	var v uint64
	for i < len(b) && b[i] >= '0' && b[i] <= '9' {
		v = v*10 + uint64(b[i]-'0')
		i++
	}
	return v
}

type store struct {
	isSQLite bool
	mu       sync.Mutex
	wf       map[uint64]uint8
	audit    map[uint64]uint8
	sq       *C.sq_store
}

func newStore(isSQLite bool) (*store, error) {
	s := &store{isSQLite: isSQLite}
	if !isSQLite {
		s.wf = make(map[uint64]uint8)
		s.audit = make(map[uint64]uint8)
		return s, nil
	}
	var cerr *C.char
	sq := C.sq_open(&cerr)
	if sq == nil {
		msg := "sqlite open failed"
		if cerr != nil {
			msg = C.GoString(cerr)
			C.free(unsafe.Pointer(cerr))
		}
		return nil, errors.New(msg)
	}
	s.sq = sq
	return s, nil
}

func (s *store) close() {
	if s.isSQLite && s.sq != nil {
		C.sq_close(s.sq)
		s.sq = nil
	}
}

func (s *store) checkRC(op string, id uint64, rc C.int) {
	if rc != C.SQLITE_DONE {
		fmt.Fprintf(os.Stderr, "sqlite %s failed (id=%d): rc=%d\n", op, id, int(rc))
		os.Exit(2)
	}
}

func (s *store) insertStarted(id uint64) {
	s.mu.Lock()
	if !s.isSQLite {
		s.wf[id] = stateStarted
	} else {
		rc := C.sq_insert_started(s.sq, C.int64_t(id))
		s.checkRC("insert wf", id, rc)
	}
	s.mu.Unlock()
}

func (s *store) insertAudit(id uint64) {
	s.mu.Lock()
	if !s.isSQLite {
		s.audit[id] = 1
	} else {
		rc := C.sq_insert_audit(s.sq, C.int64_t(id))
		s.checkRC("insert audit", id, rc)
	}
	s.mu.Unlock()
}

func (s *store) updateState(id uint64, st uint8) {
	s.mu.Lock()
	if !s.isSQLite {
		s.wf[id] = st
	} else {
		var rc C.int
		switch st {
		case stateDone:
			rc = C.sq_update_done(s.sq, C.int64_t(id))
		case stateCancelled:
			rc = C.sq_update_cancel(s.sq, C.int64_t(id))
		default:
			rc = C.sq_update_fail(s.sq, C.int64_t(id))
		}
		s.checkRC("update wf", id, rc)
	}
	s.mu.Unlock()
}

var (
	crlfCRLF         = []byte("\r\n\r\n")
	crlf             = []byte("\r\n")
	errMalformedHTTP = errors.New("malformed HTTP response")
	errRespTooLarge  = errors.New("HTTP response too large")
	errTruncatedBody = errors.New("truncated HTTP body")
)

func parseHeaders(buf []byte) (status int, contentLen int64, hdrEnd int, ok bool, err error) {
	sep := bytes.Index(buf, crlfCRLF)
	if sep < 0 {
		return 0, -1, 0, false, nil
	}
	lineEnd := bytes.Index(buf[:sep+2], crlf)
	if lineEnd < 12 {
		return 0, -1, 0, false, errMalformedHTTP
	}
	sl := buf[:lineEnd]
	if !bytes.HasPrefix(sl, []byte("HTTP/1.")) || (sl[7] != '0' && sl[7] != '1') || sl[8] != ' ' {
		return 0, -1, 0, false, errMalformedHTTP
	}
	if sl[9] < '0' || sl[9] > '9' || sl[10] < '0' || sl[10] > '9' || sl[11] < '0' || sl[11] > '9' {
		return 0, -1, 0, false, errMalformedHTTP
	}
	if len(sl) > 12 && sl[12] != ' ' {
		return 0, -1, 0, false, errMalformedHTTP
	}
	status = int(sl[9]-'0')*100 + int(sl[10]-'0')*10 + int(sl[11]-'0')
	contentLen = -1

	p := lineEnd + 2
	end := sep + 2
	for p < end {
		eol := bytes.Index(buf[p:end], crlf)
		if eol < 0 {
			return 0, -1, 0, false, errMalformedHTTP
		}
		line := buf[p : p+eol]
		if len(line) >= 15 && asciiEqualFold(line[:15], "content-length:") {
			v := bytes.Trim(line[15:], " \t")
			if len(v) == 0 {
				return 0, -1, 0, false, errMalformedHTTP
			}
			var val int64
			for _, c := range v {
				if c < '0' || c > '9' {
					return 0, -1, 0, false, errMalformedHTTP
				}
				if val > (1<<63-1-9)/10 {
					return 0, -1, 0, false, errMalformedHTTP
				}
				val = val*10 + int64(c-'0')
			}
			if contentLen >= 0 && contentLen != val {
				return 0, -1, 0, false, errMalformedHTTP
			}
			contentLen = val
		}
		p += eol + 2
	}
	return status, contentLen, sep + 4, true, nil
}

func asciiEqualFold(b []byte, lower string) bool {
	if len(b) != len(lower) {
		return false
	}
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

func doHTTPRaw(ctx context.Context, dialer *net.Dialer, addr string, id uint64, withCancel bool) (int, bool, error) {
	conn, err := dialer.DialContext(ctx, "tcp4", addr)
	if err != nil {
		return 0, false, err
	}
	defer conn.Close()

	if withCancel {
		stop := context.AfterFunc(ctx, func() {
			_ = conn.SetDeadline(time.Unix(1, 0))
		})
		defer stop()
	}

	var reqArr [128]byte
	req := reqArr[:0]
	req = append(req, "GET /wf/"...)
	req = strconv.AppendUint(req, id, 10)
	req = append(req, " HTTP/1.1\r\nHost: "...)
	req = append(req, addr...)
	req = append(req, "\r\nConnection: close\r\n\r\n"...)

	for len(req) > 0 {
		n, werr := conn.Write(req)
		if n > 0 {
			req = req[n:]
		}
		if werr != nil {
			return 0, false, werr
		}
	}

	var rxArr [256]byte
	rx := rxArr[:]
	rxLen := 0
	parsed := false
	status := 0
	var contentLen int64 = -1
	hdrEnd := 0

	for {
		if rxLen == len(rx) {
			if len(rx) >= maxRxBytes {
				return 0, false, errRespTooLarge
			}
			ncap := len(rx) * 2
			if ncap > maxRxBytes {
				ncap = maxRxBytes
			}
			nb := make([]byte, ncap)
			copy(nb, rx[:rxLen])
			rx = nb
		}
		n, rerr := conn.Read(rx[rxLen:])
		if n > 0 {
			rxLen += n
			if !parsed {
				var perr error
				status, contentLen, hdrEnd, parsed, perr = parseHeaders(rx[:rxLen])
				if perr != nil {
					return 0, false, perr
				}
			}
			if parsed && contentLen >= 0 && int64(rxLen-hdrEnd) >= contentLen {
				body := rx[hdrEnd : hdrEnd+int(contentLen)]
				return status, len(body) == 2 && body[0] == 'o' && body[1] == 'k', nil
			}
		}
		if rerr != nil {
			if errors.Is(rerr, io.EOF) {
				if !parsed {
					return 0, false, errMalformedHTTP
				}
				if contentLen >= 0 && int64(rxLen-hdrEnd) < contentLen {
					return 0, false, errTruncatedBody
				}
				body := rx[hdrEnd:rxLen]
				if contentLen >= 0 {
					body = rx[hdrEnd : hdrEnd+int(contentLen)]
				}
				return status, len(body) == 2 && body[0] == 'o' && body[1] == 'k', nil
			}
			return 0, false, rerr
		}
	}
}

func doHTTPNetHTTP(ctx context.Context, client *http.Client, baseURL string, id uint64) (int, bool, error) {
	url := baseURL + strconv.FormatUint(id, 10)
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return 0, false, err
	}
	resp, err := client.Do(req)
	if err != nil {
		return 0, false, err
	}
	defer resp.Body.Close()

	var buf [3]byte
	n, rerr := io.ReadFull(resp.Body, buf[:])
	if rerr != nil && !errors.Is(rerr, io.EOF) && !errors.Is(rerr, io.ErrUnexpectedEOF) {
		return 0, false, rerr
	}
	if rerr == nil {
		_, _ = io.Copy(io.Discard, resp.Body)
	}
	bodyOK := n == 2 && buf[0] == 'o' && buf[1] == 'k'
	return resp.StatusCode, bodyOK, nil
}

func sleepCtx(ctx context.Context, d time.Duration) bool {
	if d <= 0 {
		return ctx.Err() == nil
	}
	t := time.NewTimer(d)
	select {
	case <-t.C:
		return true
	case <-ctx.Done():
		t.Stop()
		return false
	}
}

func main() {
	rss0KiB, _ := readProcRSSKiB()

	fs := flag.NewFlagSet("workflows", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	port := fs.Int("port", 18080, "server port")
	shards := fs.Int("shards", 4, "number of 127.0.0.x shards")
	count := fs.Int64("count", 10000, "number of workflows")
	storeName := fs.String("store", "map", "store mode: map or sqlite")
	sleepMs := fs.Int64("sleep-ms", 10, "initial sleep in ms")
	retryMs := fs.Int64("retry-ms", 5, "retry backoff in ms")
	cancelAtMs := fs.Int64("cancel-at-ms", 0, "cancel remaining workflows at ms (0 = disabled)")
	implName := fs.String("impl", "go-goroutines", "implementation label")
	concurrency := fs.Int("concurrency", 0, "max concurrent active workflows (0 = unlimited)")
	rtName := fs.String("rt", "multi", "runtime mode: multi or current")
	driver := fs.String("driver", "raw", "HTTP driver: raw or nethttp")

	if err := fs.Parse(os.Args[1:]); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			os.Exit(0)
		}
		os.Exit(2)
	}
	if fs.NArg() != 0 {
		fmt.Fprintf(os.Stderr, "unexpected positional arguments: %s\n", strings.Join(fs.Args(), " "))
		os.Exit(2)
	}
	if *port < 1 || *port > 65535 {
		fmt.Fprintln(os.Stderr, "--port must be 1..65535")
		os.Exit(2)
	}
	if *shards < 1 || *shards > maxShards {
		fmt.Fprintf(os.Stderr, "--shards must be 1..%d\n", maxShards)
		os.Exit(2)
	}
	if *count < 0 || *sleepMs < 0 || *retryMs < 0 || *cancelAtMs < 0 || *concurrency < 0 {
		fmt.Fprintln(os.Stderr, "numeric arguments must be non-negative")
		os.Exit(2)
	}
	var isSQLite bool
	switch *storeName {
	case "map":
		isSQLite = false
	case "sqlite":
		isSQLite = true
	default:
		fmt.Fprintln(os.Stderr, "--store must be map or sqlite")
		os.Exit(2)
	}
	if *rtName != "multi" && *rtName != "current" {
		fmt.Fprintln(os.Stderr, "--rt must be multi or current")
		os.Exit(2)
	}
	if *driver != "raw" && *driver != "nethttp" {
		fmt.Fprintln(os.Stderr, "--driver must be raw or nethttp")
		os.Exit(2)
	}

	st, err := newStore(isSQLite)
	if err != nil {
		fmt.Fprintf(os.Stderr, "store init failed: %v\n", err)
		os.Exit(2)
	}
	defer st.close()

	addrs := make([]string, *shards)
	baseURLs := make([]string, *shards)
	for s := 0; s < *shards; s++ {
		addrs[s] = fmt.Sprintf("127.0.0.%d:%d", s+1, *port)
		baseURLs[s] = fmt.Sprintf("http://%s/wf/", addrs[s])
	}

	dialer := &net.Dialer{Timeout: 30 * time.Second}
	var httpClient *http.Client
	useNetHTTP := *driver == "nethttp"
	if useNetHTTP {
		tr := &http.Transport{
			DialContext:        dialer.DialContext,
			DisableKeepAlives:  true,
			MaxConnsPerHost:    0,
			DisableCompression: true,
		}
		httpClient = &http.Client{Transport: tr}
	}

	var sem chan struct{}
	if *concurrency > 0 && int64(*concurrency) < *count {
		sem = make(chan struct{}, *concurrency)
	}

	sleepDur := time.Duration(*sleepMs) * time.Millisecond
	retryDur := time.Duration(*retryMs) * time.Millisecond
	withCancel := *cancelAtMs > 0
	numShards := uint64(*shards)
	total := uint64(*count)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	var (
		started     atomic.Uint64
		completed   atomic.Uint64
		cleanedUp   atomic.Uint64
		failed      atomic.Uint64
		retries     atomic.Uint64
		branches    atomic.Uint64
		waiting     atomic.Int64
		peakWaiting atomic.Int64

		ledgerMu  sync.Mutex
		committed uint64
		checksum  uint64

		cancelMu     sync.Mutex
		allFinished  bool
		cancelFired  atomic.Bool
		cancelFireNs atomic.Int64
	)

	updatePeak := func(cur int64) {
		for {
			prev := peakWaiting.Load()
			if cur <= prev {
				return
			}
			if peakWaiting.CompareAndSwap(prev, cur) {
				return
			}
		}
	}

	t0 := time.Now()
	var cancelTimer *time.Timer
	if withCancel {
		cancelTimer = time.AfterFunc(time.Duration(*cancelAtMs)*time.Millisecond, func() {
			cancelMu.Lock()
			if !allFinished {
				cancelFireNs.Store(time.Since(t0).Nanoseconds())
				cancelFired.Store(true)
				cancel()
			}
			cancelMu.Unlock()
		})
	}

	var wg sync.WaitGroup
	for id := uint64(0); id < total; id++ {
		if withCancel && ctx.Err() != nil {
			break
		}
		if sem != nil {
			if withCancel {
				select {
				case sem <- struct{}{}:
				case <-ctx.Done():
					goto doneLaunch
				}
			} else {
				sem <- struct{}{}
			}
		}
		if withCancel && ctx.Err() != nil {
			if sem != nil {
				<-sem
			}
			break
		}
		wg.Add(1)
		go func(id uint64) {
			defer wg.Done()
			if sem != nil {
				defer func() { <-sem }()
			}
			if withCancel && ctx.Err() != nil {
				return
			}

			// Step 1: insert started
			st.insertStarted(id)
			started.Add(1)
			updatePeak(waiting.Add(1))

			markCancelled := func() {
				st.updateState(id, stateCancelled)
				cleanedUp.Add(1)
				waiting.Add(-1)
			}
			markFailed := func() {
				st.updateState(id, stateFailed)
				failed.Add(1)
				waiting.Add(-1)
			}

			// Step 2: initial sleep
			if sleepDur > 0 && !sleepCtx(ctx, sleepDur) {
				markCancelled()
				return
			}

			// Step 3: HTTP GET with up to 3 attempts
			shard := id % numShards
			var finalAttempt uint64
			for attempt := uint64(1); attempt <= 3; attempt++ {
				if withCancel && ctx.Err() != nil {
					markCancelled()
					return
				}
				var (
					status int
					bodyOK bool
					herr   error
				)
				if useNetHTTP {
					status, bodyOK, herr = doHTTPNetHTTP(ctx, httpClient, baseURLs[shard], id)
				} else {
					status, bodyOK, herr = doHTTPRaw(ctx, dialer, addrs[shard], id, withCancel)
				}
				if herr != nil {
					if withCancel && ctx.Err() != nil {
						markCancelled()
						return
					}
					markFailed()
					return
				}
				if status == 200 && bodyOK {
					finalAttempt = attempt
					break
				}
				if status == 503 && attempt < 3 {
					retries.Add(1)
					if !sleepCtx(ctx, retryDur) {
						markCancelled()
						return
					}
					continue
				}
				markFailed()
				return
			}

			if withCancel && ctx.Err() != nil {
				markCancelled()
				return
			}

			// Step 4: audit for even IDs
			if (id & 1) == 0 {
				st.insertAudit(id)
				branches.Add(1)
			}

			// Step 5: mark done and commit to ledger
			st.updateState(id, stateDone)
			contrib := mix64(id ^ mix64(finalAttempt))
			ledgerMu.Lock()
			committed++
			checksum += contrib
			ledgerMu.Unlock()
			completed.Add(1)
			waiting.Add(-1)
		}(id)
	}
doneLaunch:
	wg.Wait()
	elapsedNs := time.Since(t0).Nanoseconds()

	var cancelDelayUs uint64
	var cancelFromDeadlineUs uint64
	if withCancel {
		cancelTimer.Stop()
		cancelMu.Lock()
		allFinished = true
		fired := cancelFired.Load()
		fireNs := cancelFireNs.Load()
		cancelMu.Unlock()
		if fired {
			if elapsedNs > fireNs {
				cancelDelayUs = uint64(elapsedNs-fireNs) / 1000
			}
			schedNs := *cancelAtMs * 1_000_000
			if elapsedNs > schedNs {
				cancelFromDeadlineUs = uint64(elapsedNs-schedNs) / 1000
			}
		}
	}

	_ = committed
	wallMs := uint64(elapsedNs) / 1000000
	rssEnd, rssKiB := readProcRSSKiB()
	if rssEnd > rssKiB {
		rssKiB = rssEnd
	}
	var rssDeltaKiB uint64
	if rssKiB > rss0KiB {
		rssDeltaKiB = rssKiB - rss0KiB
	}

	implJSON, _ := json.Marshal(*implName)
	stStarted := started.Load()
	stCompleted := completed.Load()
	stCleaned := cleanedUp.Load()
	stFailed := failed.Load()
	stRetries := retries.Load()
	stBranches := branches.Load()
	stPeak := peakWaiting.Load()

	fmt.Printf("{\"suite\":\"workflows\",\"impl\":%s,\"store\":\"%s\",\"count\":%d,\"started\":%d,\"completed\":%d,\"cleaned_up\":%d,\"failed\":%d,\"retries\":%d,\"branches\":%d,\"peak_waiting\":%d,\"wall_ms\":%d,\"cancel_delay_us\":%d,\"cancel_from_deadline_us\":%d,\"rss_delta_kib\":%d,\"rss_kib\":%d,\"checksum\":%d}\n",
		string(implJSON), *storeName, total, stStarted, stCompleted, stCleaned,
		stFailed, stRetries, stBranches, stPeak, wallMs, cancelDelayUs, cancelFromDeadlineUs,
		rssDeltaKiB, rssKiB, checksum)

	ok := stFailed == 0
	if !withCancel {
		ok = ok && stCompleted == total
	} else {
		ok = ok && stCompleted+stCleaned == stStarted
	}
	if !ok {
		os.Exit(1)
	}
}