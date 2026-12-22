package main

import (
	"slices"
	"sync"
	"syscall"
	"time"
)

// splitmix64 finalizer: every workload's unit of CPU work and of checksum folding.
func mix(x uint64) uint64 {
	x += 0x9e3779b97f4a7c15
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9
	x = (x ^ (x >> 27)) * 0x94d049bb133111eb
	return x ^ (x >> 31)
}

// steps sequentially dependent mixing steps: no closed form, no vector form.
func spin(seed, steps uint64) uint64 {
	x := seed
	for i := uint64(0); i < steps; i++ {
		x = mix(x ^ i)
	}
	return x
}

func fold(acc, v uint64) uint64 { return mix(acc ^ v) }

var epoch = time.Now()

func nowNs() uint64 { return uint64(time.Since(epoch)) }

// CPU time every thread of this process has used so far, user and system.
func cpuNs() uint64 {
	var ru syscall.Rusage
	if err := syscall.Getrusage(syscall.RUSAGE_SELF, &ru); err != nil {
		panic(err)
	}
	return uint64(ru.Utime.Nano() + ru.Stime.Nano())
}

// A measured region: where it began, then how long it took, in monotonic and process CPU time.
type span struct{ wall, cpu uint64 }

func regionBegin() span {
	cpu := cpuNs()
	return span{nowNs(), cpu}
}

func (begin span) end() span {
	wall := nowNs() - begin.wall
	return span{wall, cpuNs() - begin.cpu}
}

func sleepUntil(due uint64) uint64 {
	if now := nowNs(); now < due {
		time.Sleep(time.Duration(due - now))
	}
	if woke := nowNs(); woke > due {
		return woke - due
	}
	return 0
}

type result struct {
	span
	idleCPU, ops, p50, p99, p999, max, checksum uint64
}

func pct(sorted []uint64, permille uint64) uint64 {
	if len(sorted) == 0 {
		return 0
	}
	n := uint64(len(sorted))
	idx := (n*permille+999)/1000 - 1
	return sorted[min(idx, n-1)]
}

func (r *result) percentiles(samples []uint64) {
	slices.Sort(samples)
	r.p50 = pct(samples, 500)
	r.p99 = pct(samples, 990)
	r.p999 = pct(samples, 999)
	r.max = pct(samples, 1000)
}

type tally struct{ sum, xor uint64 }

func (t *tally) add(v uint64) {
	x := mix(v)
	t.sum += x
	t.xor ^= x
}

func (t *tally) merge(other tally) {
	t.sum += other.sum
	t.xor ^= other.xor
}

func (t tally) checksum() uint64 { return mix(t.sum ^ mix(t.xor)) }

// Each result has its own completion signal so the caller can join in order.
// The flood workload records only the time to submit each goroutine.
func forkFold(acc uint64, n int, samples []uint64, run func(int) uint64) uint64 {
	tasks := make([]struct {
		done  sync.WaitGroup
		value uint64
	}, n)
	for i := range tasks {
		t := &tasks[i]
		t.done.Add(1)
		var start uint64
		if samples != nil {
			start = nowNs()
		}
		go func() {
			t.value = run(i)
			t.done.Done()
		}()
		if samples != nil {
			samples[i] = nowNs() - start
		}
	}
	for i := range tasks {
		tasks[i].done.Wait()
		acc = fold(acc, tasks[i].value)
	}
	return acc
}
