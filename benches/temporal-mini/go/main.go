// Idiomatic Go reference implementation matching `bflow`'s exact binary WAL format,
// IEEE CRC-32 framing, event history, deterministic replay, and benchmark workload.
package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"hash/crc32"
	"os"
	"strconv"
	"unicode/utf8"
)

var walFileHeader = [8]byte{'B', 'F', 'W', 'A', 'L', '0', '0', '1'}

const (
	walFrameMagic    uint32 = 0x314C5742
	walHeaderBytes          = 44
	walTrailerBytes         = 4
	walOverheadBytes        = walHeaderBytes + walTrailerBytes
	fnvOffsetBasis   uint64 = 14695981039346656037
	fnvPrime         uint64 = 1099511628211
)

type EventKind uint8

const (
	KindWorkflowStarted   EventKind = 1
	KindStepScheduled     EventKind = 2
	KindStepCompleted     EventKind = 3
	KindStepFailed        EventKind = 4
	KindTimerStarted      EventKind = 5
	KindTimerFired        EventKind = 6
	KindSignalReceived    EventKind = 7
	KindRandomGenerated   EventKind = 8
	KindWorkflowCompleted EventKind = 9
	KindWorkflowFailed    EventKind = 10
	KindSignalMissed      EventKind = 11
)

type Event struct {
	WorkflowID  uint64
	Seq         uint64
	Kind        EventKind
	TimestampMs uint64
	AuxU64      uint64
	Key         string
	Payload     string
}

var (
	errNonDeterminism = errors.New("non-determinism detected")
	errBadHeader      = errors.New("bad WAL file header")
	errBadMagic       = errors.New("bad WAL frame magic")
	errTruncated      = errors.New("truncated WAL frame")
	errChecksum       = errors.New("WAL checksum mismatch")
	errUnknownKind    = errors.New("unknown event kind")
	errInvalidUTF8    = errors.New("invalid UTF-8")
)

func mixU32(acc uint64, v uint32) uint64 {
	return (acc ^ uint64(v)) * fnvPrime
}

func mixString(acc uint64, s string) uint64 {
	h := acc
	for i := 0; i < len(s); i++ {
		h = (h ^ uint64(s[i])) * fnvPrime
	}
	return h
}

func encodeFrame(buf []byte, wfID, seq uint64, kind EventKind, ts, aux uint64, key, payload string) ([]byte, uint32) {
	start := len(buf)
	need := walOverheadBytes + len(key) + len(payload)
	if cap(buf)-start < need {
		grown := make([]byte, start, (start+need)*2)
		copy(grown, buf)
		buf = grown
	}
	buf = buf[:start+need]
	frame := buf[start:]
	binary.LittleEndian.PutUint32(frame[0:4], walFrameMagic)
	frame[4] = 0
	frame[5] = byte(kind)
	binary.LittleEndian.PutUint16(frame[6:8], uint16(len(key)))
	binary.LittleEndian.PutUint64(frame[8:16], wfID)
	binary.LittleEndian.PutUint64(frame[16:24], seq)
	binary.LittleEndian.PutUint64(frame[24:32], ts)
	binary.LittleEndian.PutUint64(frame[32:40], aux)
	binary.LittleEndian.PutUint32(frame[40:44], uint32(len(payload)))
	copy(frame[44:], key)
	copy(frame[44+len(key):], payload)
	bodyEnd := walHeaderBytes + len(key) + len(payload)
	crc := crc32.ChecksumIEEE(frame[:bodyEnd])
	binary.LittleEndian.PutUint32(frame[bodyEnd:bodyEnd+4], crc)
	return buf, crc
}

func verifyWALFile(path string) error {
	data, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	if len(data) < 8 || !bytes.Equal(data[:8], walFileHeader[:]) {
		return errBadHeader
	}
	pos := 8
	events := 0
	rolling := fnvOffsetBasis
	for pos < len(data) {
		if len(data)-pos < walOverheadBytes {
			return errTruncated
		}
		if binary.LittleEndian.Uint32(data[pos:pos+4]) != walFrameMagic {
			return errBadMagic
		}
		tag := data[pos+5]
		if tag < 1 || tag > 11 {
			return errUnknownKind
		}
		klen := int(binary.LittleEndian.Uint16(data[pos+6 : pos+8]))
		plen := int(binary.LittleEndian.Uint32(data[pos+40 : pos+44]))
		bodyLen := walHeaderBytes + klen + plen
		frameLen := bodyLen + walTrailerBytes
		if frameLen > len(data)-pos {
			return errTruncated
		}
		stored := binary.LittleEndian.Uint32(data[pos+bodyLen : pos+frameLen])
		calc := crc32.ChecksumIEEE(data[pos : pos+bodyLen])
		if stored != calc {
			return errChecksum
		}
		kStart := pos + walHeaderBytes
		kEnd := kStart + klen
		if !utf8.Valid(data[kStart:kEnd]) || !utf8.Valid(data[kEnd:kEnd+plen]) {
			return errInvalidUTF8
		}
		rolling = mixU32(rolling, stored)
		events++
		pos += frameLen
	}
	fmt.Printf("ok events=%d bytes=%d rolling_hash=%d\n", events, pos, rolling)
	return nil
}

type WorkflowCtx interface {
	Step(key string, fn func() string) (string, error)
}

type ReplayState struct {
	wfID      uint64
	wfName    string
	events    []Event
	cursor    int
	nowMs     uint64
	walBuf    []byte
	walFrames uint64
	walHash   uint64
}

func newReplayState(bufCap int) *ReplayState {
	return &ReplayState{
		events:  make([]Event, 0, 24),
		walBuf:  make([]byte, 0, bufCap),
		walHash: fnvOffsetBasis,
	}
}

func (s *ReplayState) prepareFresh(wfID uint64, wfName string) {
	s.wfID = wfID
	s.wfName = wfName
	s.events = s.events[:0]
	s.cursor = 0
	s.nowMs = 0
}

func (s *ReplayState) rewind() {
	s.cursor = 0
	if len(s.events) > 0 && s.events[0].Kind == KindWorkflowStarted {
		s.nowMs = s.events[0].TimestampMs
	}
}

func (s *ReplayState) appendLive(kind EventKind, aux uint64, key, payload string) {
	seq := uint64(len(s.events) + 1)
	var crc uint32
	s.walBuf, crc = encodeFrame(s.walBuf, s.wfID, seq, kind, s.nowMs, aux, key, payload)
	s.walFrames++
	s.walHash = mixU32(s.walHash, crc)
	s.events = append(s.events, Event{
		WorkflowID:  s.wfID,
		Seq:         seq,
		Kind:        kind,
		TimestampMs: s.nowMs,
		AuxU64:      aux,
		Key:         key,
		Payload:     payload,
	})
	s.cursor = len(s.events)
}

func (s *ReplayState) begin(seed uint64) error {
	if s.cursor < len(s.events) {
		ev := &s.events[s.cursor]
		if ev.Kind != KindWorkflowStarted || ev.Key != s.wfName || ev.AuxU64 != seed {
			return errNonDeterminism
		}
		s.nowMs = ev.TimestampMs
		s.cursor++
		return nil
	}
	s.appendLive(KindWorkflowStarted, seed, s.wfName, "")
	return nil
}

func (s *ReplayState) complete(out string) error {
	if s.cursor < len(s.events) {
		ev := &s.events[s.cursor]
		if ev.Kind != KindWorkflowCompleted || ev.Key != s.wfName {
			return errNonDeterminism
		}
		s.cursor++
		return nil
	}
	s.appendLive(KindWorkflowCompleted, 0, s.wfName, out)
	return nil
}

func (s *ReplayState) Step(key string, fn func() string) (string, error) {
	if s.cursor < len(s.events) {
		sched := &s.events[s.cursor]
		if sched.Kind != KindStepScheduled || sched.Key != key || sched.AuxU64 != 1 {
			return "", errNonDeterminism
		}
		s.cursor++
		if s.cursor < len(s.events) {
			done := &s.events[s.cursor]
			if done.Kind != KindStepCompleted || done.Key != key || done.AuxU64 != 1 {
				return "", errNonDeterminism
			}
			s.cursor++
			return done.Payload, nil
		}
		out := fn()
		s.appendLive(KindStepCompleted, 1, key, out)
		return out, nil
	}
	s.appendLive(KindStepScheduled, 1, key, "")
	out := fn()
	s.appendLive(KindStepCompleted, 1, key, out)
	return out, nil
}

func payloadFor(step, n uint64) string {
	var tmp [32]byte
	b := append(tmp[:0], "ok-"...)
	b = strconv.AppendUint(b, step, 10)
	b = append(b, '-')
	b = strconv.AppendUint(b, n, 10)
	return string(b)
}

func wfSeq3(ctx WorkflowCtx, id uint64) (string, error) {
	a, err := ctx.Step("step_1", func() string { return payloadFor(1, id) })
	if err != nil {
		return "", err
	}
	b, err := ctx.Step("step_2", func() string { return payloadFor(2, id+uint64(len(a))) })
	if err != nil {
		return "", err
	}
	return ctx.Step("step_3", func() string { return payloadFor(3, id+uint64(len(b))) })
}

func wfSeq10(ctx WorkflowCtx, id uint64) (string, error) {
	names := [10]string{
		"step_1", "step_2", "step_3", "step_4", "step_5",
		"step_6", "step_7", "step_8", "step_9", "step_10",
	}
	var p string
	var err error
	for i := 0; i < 10; i++ {
		step := uint64(i + 1)
		prevLen := uint64(len(p))
		p, err = ctx.Step(names[i], func() string { return payloadFor(step, id+prevLen) })
		if err != nil {
			return "", err
		}
	}
	return p, nil
}

func main() {
	if len(os.Args) < 2 {
		fmt.Println("usage: bflow-go <bench|verify-wal>")
		return
	}
	switch os.Args[1] {
	case "verify-wal":
		if len(os.Args) < 3 {
			os.Exit(2)
		}
		if err := verifyWALFile(os.Args[2]); err != nil {
			fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
			os.Exit(1)
		}
	case "bench":
		fs := flag.NewFlagSet("bench", flag.ExitOnError)
		mode := fs.String("mode", "in-mem", "in-mem|fsync|buffered")
		steps := fs.Uint64("steps", 3, "3|10")
		workflows := fs.Uint64("workflows", 50000, "workflow count")
		batch := fs.Uint64("batch", 250, "group-commit batch size")
		walPath := fs.String("wal", "/tmp/bflow-go-bench.wal", "wal path")
		replayEach := fs.Bool("replay", false, "replay each workflow")
		_ = fs.Parse(os.Args[2:])

		effBatch := *batch
		if effBatch == 0 {
			effBatch = 1
		}
		if *mode != "in-mem" && *mode != "fsync" && *mode != "buffered" {
			fmt.Fprintf(os.Stderr, "bflow-go: unknown --mode %q\n", *mode)
			os.Exit(2)
		}
		if *steps != 3 && *steps != 10 {
			fmt.Fprintf(os.Stderr, "bflow-go: --steps must be 3 or 10\n")
			os.Exit(2)
		}

		eventsPerWf := uint64(8)
		wfName := "seq3"
		if *steps == 10 {
			eventsPerWf = 22
			wfName = "seq10"
		}
		bufCap := int(effBatch*eventsPerWf*72 + 1024)
		st := newReplayState(bufCap)
		var ctx WorkflowCtx = st

		var file *os.File
		var err error
		if *mode != "in-mem" {
			file, err = os.OpenFile(*walPath, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
			if err != nil {
				fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
				os.Exit(1)
			}
			if _, err = file.Write(walFileHeader[:]); err != nil {
				fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
				os.Exit(1)
			}
		}

		var bytesWritten uint64 = 8
		var commits uint64
		var rollingHash uint64 = fnvOffsetBasis
		var outHash uint64 = fnvOffsetBasis
		var totalEvents uint64
		var inBatch uint64

		flush := func() error {
			if len(st.walBuf) == 0 && st.walFrames == 0 {
				return nil
			}
			if file != nil {
				if _, err := file.Write(st.walBuf); err != nil {
					return err
				}
				if *mode == "fsync" {
					if err := file.Sync(); err != nil {
						return err
					}
				}
			}
			bytesWritten += uint64(len(st.walBuf))
			commits++
			rollingHash = st.walHash
			st.walBuf = st.walBuf[:0]
			st.walFrames = 0
			return nil
		}

		for i := uint64(0); i < *workflows; i++ {
			wfID := i + 1
			st.prepareFresh(wfID, wfName)
			if err = st.begin(wfID); err != nil {
				os.Exit(1)
			}
			var res string
			if *steps == 3 {
				res, err = wfSeq3(ctx, wfID)
			} else {
				res, err = wfSeq10(ctx, wfID)
			}
			if err != nil {
				os.Exit(1)
			}
			if err = st.complete(res); err != nil {
				os.Exit(1)
			}
			outHash = mixString(outHash, res)
			totalEvents += eventsPerWf

			if *replayEach {
				st.rewind()
				if err = st.begin(wfID); err != nil {
					os.Exit(1)
				}
				var rep string
				if *steps == 3 {
					rep, err = wfSeq3(ctx, wfID)
				} else {
					rep, err = wfSeq10(ctx, wfID)
				}
				if err != nil || rep != res {
					os.Exit(3)
				}
				if err = st.complete(rep); err != nil {
					os.Exit(1)
				}
			}

			inBatch++
			if inBatch >= effBatch {
				if err = flush(); err != nil {
					fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
					os.Exit(1)
				}
				inBatch = 0
			}
		}
		if inBatch > 0 {
			if err = flush(); err != nil {
				fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
				os.Exit(1)
			}
		}
		if file != nil {
			if err = file.Close(); err != nil {
				fmt.Fprintf(os.Stderr, "bflow-go: %v\n", err)
				os.Exit(1)
			}
		}
		finalChecksum := mixU32(outHash, uint32(rollingHash&0xFFFF_FFFF))
		repFlag := 0
		if *replayEach {
			repFlag = 1
		}
		fmt.Printf("mode=%s steps=%d workflows=%d batch=%d replay=%d events=%d wal_bytes=%d commits=%d checksum=%d\n",
			*mode, *steps, *workflows, effBatch, repFlag, totalEvents, bytesWritten, commits, finalChecksum)
	default:
		os.Exit(2)
	}
}
