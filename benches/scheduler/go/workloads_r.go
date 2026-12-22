package main

import (
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"runtime"
	"slices"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

func checkTCP(err error) {
	if err == nil {
		return
	}
	if errors.Is(err, syscall.EMFILE) || errors.Is(err, syscall.ENFILE) {
		fmt.Fprintf(os.Stderr, "r1: %v; need ulimit -n >= 2*N + 64\n", err)
		os.Exit(3)
	}
	fmt.Fprintln(os.Stderr, "r1:", err)
	os.Exit(4)
}

func r1(arg string) result {
	a := numbers(arg, 2)
	n, rounds := a[0], a[1]
	if n == 0 || rounds == 0 {
		usage()
	}

	// Establish all loopback connections and start a reader on each before
	// timing the readiness rounds. Only one token per pair is outstanding.
	server, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	checkTCP(err)
	addr := server.Addr().(*net.TCPAddr)
	pairs := make([]struct{ tx, rx *net.TCPConn }, n)
	for i := range pairs {
		p := &pairs[i]
		p.tx, err = net.DialTCP("tcp4", nil, addr)
		checkTCP(err)
		p.rx, err = server.AcceptTCP()
		checkTCP(err)
		checkTCP(p.tx.SetNoDelay(true))
		checkTCP(p.rx.SetNoDelay(true))
	}
	server.Close()

	values := make([]uint64, n)
	var ready, round sync.WaitGroup
	ready.Add(n)
	for i := range pairs {
		go func() {
			var buf [8]byte
			ready.Done()
			for range rounds {
				_, err := io.ReadFull(pairs[i].rx, buf[:])
				checkTCP(err)
				values[i] = binary.NativeEndian.Uint64(buf[:])
				round.Done()
			}
		}()
	}
	ready.Wait()
	var t tally
	var buf [8]byte
	start := regionBegin()
	for r := range rounds {
		round.Add(n)
		for i := range pairs {
			binary.NativeEndian.PutUint64(buf[:], uint64(r)*uint64(n)+uint64(i)+1)
			_, err := pairs[i].tx.Write(buf[:])
			checkTCP(err)
		}
		round.Wait()
		for _, v := range values {
			t.add(v)
		}
	}
	took := start.end()
	for _, p := range pairs {
		p.tx.Close()
		p.rx.Close()
	}
	return result{span: took, ops: uint64(n) * uint64(rounds), checksum: t.checksum()}
}

func r2(arg string) result {
	a := numbers(arg, 2)
	n, waves := a[0], a[1]
	if n == 0 || waves == 0 {
		usage()
	}
	latencies := make([]uint64, n*waves)
	r := result{ops: uint64(len(latencies))}
	start := regionBegin()
	for w := range waves {
		r.checksum = forkFold(r.checksum, n, nil, func(i int) uint64 {
			t0 := nowNs()
			v := spin(uint64(w)*10000+uint64(i)+1, 2000)
			if (w*31+i)%100 == 0 {
				time.Sleep(5 * time.Millisecond)
			} else {
				time.Sleep(500 * time.Microsecond)
			}
			latencies[w*n+i] = nowNs() - t0
			return v
		})
	}
	r.span = start.end()
	r.percentiles(latencies)
	return r
}

func r3(arg string) result {
	a := numbers(arg, 4)
	hogs, steps, probes, iters := a[0], uint64(a[1]), a[2], a[3]
	if probes == 0 || iters == 0 {
		usage()
	}
	lags := make([]uint64, probes*iters)
	start := regionBegin()
	acc := forkFold(0, hogs+probes, nil, func(i int) uint64 {
		if i < hogs {
			return spin(1000+uint64(i), steps)
		}
		p := i - hogs
		x := uint64(p + 1)
		for k := range iters {
			due := start.wall + uint64(k+1)*uint64(time.Millisecond)
			lags[p*iters+k] = sleepUntil(due)
			x = spin(x, 15000)
		}
		return x
	})
	r := result{span: start.end(), ops: uint64(len(lags)), checksum: acc}
	r.percentiles(lags)
	return r
}

func r4(arg string) result {
	n := number(arg)
	if n == 0 {
		usage()
	}
	samples := make([]uint64, n)
	start := regionBegin()
	acc := forkFold(0, n, samples, func(i int) uint64 {
		return spin(uint64(i+1), 32)
	})
	r := result{span: start.end(), ops: uint64(n), checksum: acc}
	r.percentiles(samples)
	return r
}

type monitor struct {
	lags     []uint64
	ready    atomic.Uint64
	consumed int
	sink     atomic.Uint64
}

func window(sec int, ops uint64, lags []uint64) {
	slices.Sort(lags)
	fmt.Printf("WINDOW sec=%d ops=%d width=%d lag_p50_ns=%d lag_p99_ns=%d\n",
		sec, ops, runtime.GOMAXPROCS(0), pct(lags, 500), pct(lags, 990))
}

func steady(arg string) result {
	a := numbers(arg, 2)
	ms, workers := a[0], a[1]
	if ms == 0 {
		usage()
	}
	var probes [4]monitor
	for p := range probes {
		probes[p].lags = make([]uint64, ms)
	}
	// Each probe publishes an immutable prefix. Append each sample exactly
	// once, retaining all windows for the final latency distribution.
	samples := make([]uint64, 0, ms*len(probes))
	collect := func() []uint64 {
		lo := len(samples)
		for p := range probes {
			m := &probes[p]
			ready := int(m.ready.Load())
			samples = append(samples, m.lags[m.consumed:ready]...)
			m.consumed = ready
		}
		return samples[lo:]
	}

	var wg sync.WaitGroup
	var ops, sink atomic.Uint64
	wg.Add(workers + len(probes))
	start := regionBegin()
	deadline := start.wall + uint64(ms)*uint64(time.Millisecond)
	for i := range workers {
		go func() {
			x := uint64(i + 1)
			for nowNs() < deadline {
				x = spin(x, 50000)
				ops.Add(1)
			}
			sink.Store(x)
			wg.Done()
		}()
	}
	for p := range probes {
		m := &probes[p]
		go func() {
			for k := 0; k < ms && nowNs() < deadline; k++ {
				due := start.wall + uint64(k+1)*uint64(time.Millisecond)
				m.lags[k] = sleepUntil(due)
				m.ready.Store(uint64(k + 1))
				m.sink.Store(spin(uint64(p+1), 5000))
			}
			wg.Done()
		}()
	}
	var prev uint64
	for sec := 1; sec*1000 < ms; sec++ {
		sleepUntil(start.wall + uint64(sec)*uint64(time.Second))
		current := ops.Load()
		window(sec, current-prev, collect())
		prev = current
	}
	wg.Wait()
	r := result{span: start.end(), ops: ops.Load()}
	tail := collect()
	if ms%1000 == 0 {
		window(ms/1000, r.ops-prev, tail)
	}
	r.percentiles(samples)
	return r
}
