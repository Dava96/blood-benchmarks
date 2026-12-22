package main

import (
	"fmt"
	"os"
	"slices"
	"strings"
	"sync"
	"time"
)

func s1(arg string) result {
	n := number(arg)
	switch n {
	case 16, 64, 128, 256, 512:
	default:
		usage()
	}
	watchdog := time.AfterFunc(5*time.Second, func() {
		fmt.Fprintln(os.Stderr, "workload=s1 status=TIMEOUT")
		os.Exit(3)
	})
	start := regionBegin()
	acc := forkFold(0, n, nil, func(i int) uint64 {
		x := uint64(i + 1)
		for range 8 {
			x = spin(x, 2048)
			time.Sleep(500 * time.Microsecond)
		}
		return x
	})
	took := start.end()
	watchdog.Stop()
	return result{span: took, ops: uint64(n) * 8, checksum: acc}
}

// For binary trees, gap is the depth decrement of the inline subtree.
func tree(d, gap int, seed uint64) uint64 {
	steps, delta := uint64(8), uint64(1)
	if gap == 3 {
		steps, delta = 16, 3
	}
	if d < gap {
		return spin(seed, steps)
	}
	var left uint64
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		left = tree(d-1, gap, mix(seed))
		wg.Done()
	}()
	right := tree(d-gap, gap, mix(seed^delta))
	wg.Wait()
	return mix(left ^ mix(right^uint64(d)))
}

func fan4(d int, seed uint64) uint64 {
	if d == 0 {
		return spin(seed, 8)
	}
	var children [3]uint64
	var done [3]sync.WaitGroup
	for k := range children {
		done[k].Add(1)
		go func() {
			children[k] = fan4(d-1, mix(seed^uint64(k)))
			done[k].Done()
		}()
	}
	last := fan4(d-1, mix(seed^3))
	acc := uint64(d)
	for k := range children {
		done[k].Wait()
		acc = fold(acc, children[k])
	}
	return fold(acc, last)
}

// Forking all but one child at each branch gives leaves - 1 forks.
func forks(depth, gap int) uint64 {
	if gap == 4 {
		leaves := uint64(1)
		for range depth {
			leaves *= 4
		}
		return leaves - 1
	}
	leaves := [3]uint64{1, 1, 1}
	for d := gap; d <= depth; d++ {
		leaves[d%3] = leaves[(d-1)%3] + leaves[(d-gap)%3]
	}
	return leaves[depth%3] - 1
}

func s2(arg string) result {
	mode, depth, _ := strings.Cut(arg, ":")
	d := number(depth)
	start := regionBegin()
	var acc uint64
	var gap int
	switch mode {
	case "bal":
		gap = 2
		acc = tree(d, 2, 1)
	case "unbal":
		gap = 3
		acc = tree(d, 3, 7)
	case "fan4":
		gap = 4
		acc = fan4(d, 3)
	default:
		usage()
	}
	return result{span: start.end(), ops: forks(d, gap), checksum: acc}
}

func s3(arg string) result {
	a := numbers(arg, 3)
	n, shards, steps := a[0], a[1], uint64(a[2])
	if n == 0 || shards == 0 {
		usage()
	}
	counters := make([]struct {
		mu     sync.Mutex
		n, acc uint64
	}, shards)
	var wg sync.WaitGroup
	wg.Add(n)
	start := regionBegin()
	for i := range n {
		c := &counters[i%shards]
		go func() {
			for range 10000 {
				c.mu.Lock()
				c.n++
				c.acc ^= spin(c.n, steps)
				c.mu.Unlock()
			}
			wg.Done()
		}()
	}
	wg.Wait()
	var acc uint64
	for i := range counters {
		c := &counters[i]
		acc = fold(acc, mix(c.acc^c.n))
	}
	return result{span: start.end(), ops: uint64(n) * 10000, checksum: acc}
}

func s4(arg string) result {
	mode, value, _ := strings.Cut(arg, ":")
	capacity, depth, total := number(value), 0, 40000
	producers, consumers := 1, 1
	switch mode {
	case "spsc":
	case "mpsc":
		producers = 4
	case "spmc":
		consumers = 4
	case "mpmc":
		producers, consumers = 4, 4
	case "pipe":
		capacity, depth, total = 64, capacity, total/2
	default:
		usage()
	}
	if capacity == 0 {
		usage()
	}
	drain := mode == "spmc" || mode == "pipe"
	channels := make([]chan uint64, depth+1)
	for k := range channels {
		channels[k] = make(chan uint64, capacity)
	}
	results := make([]tally, consumers)
	var wg sync.WaitGroup
	wg.Add(depth + consumers + producers)
	start := regionBegin()
	for k := range depth {
		go func() {
			for v := range channels[k] {
				channels[k+1] <- mix(v ^ uint64(k))
			}
			close(channels[k+1])
			wg.Done()
		}()
	}
	for i := range consumers {
		go func() {
			var t tally
			if drain {
				for v := range channels[depth] {
					t.add(v)
				}
			} else {
				for range total / consumers {
					t.add(<-channels[depth])
				}
			}
			results[i] = t
			wg.Done()
		}()
	}
	for p := range producers {
		go func() {
			for i := range total / producers {
				channels[0] <- uint64(p*100000 + i + 1)
			}
			if drain {
				close(channels[0])
			}
			wg.Done()
		}()
	}
	wg.Wait()
	var t tally
	for _, local := range results {
		t.merge(local)
	}
	return result{span: start.end(), ops: uint64(total), checksum: t.checksum()}
}

func s5(arg string) result {
	a := numbers(arg, 2)
	idle, bursts := time.Duration(a[0])*time.Millisecond, a[1]
	if bursts == 0 {
		usage()
	}
	times := make([]uint64, bursts)
	r := result{ops: uint64(bursts) * 10000}
	for b := range bursts {
		start := regionBegin()
		r.checksum = forkFold(r.checksum, 10000, nil, func(i int) uint64 {
			return spin(uint64(b)*100000+uint64(i)+1, 64)
		})
		took := start.end()
		times[b] = took.wall
		r.wall += took.wall
		r.cpu += took.cpu
		if b+1 < bursts {
			cpu := cpuNs()
			time.Sleep(idle)
			r.idleCPU += cpuNs() - cpu
		}
	}
	slices.Sort(times)
	r.p50, r.max = pct(times, 500), pct(times, 1000)
	return r
}

func s6(arg string) result {
	start := regionBegin()
	r := result{ops: 4096}
	switch arg {
	case "99", "90":
		heavy, steps := 10, uint64(2000000)
		if arg == "90" {
			heavy, steps = 102, 200000
		}
		r.ops = 1024
		r.checksum = forkFold(0, 1024, nil, func(i int) uint64 {
			if i < heavy {
				return spin(uint64(i+1), steps)
			}
			return spin(uint64(i+1), 2000)
		})
	case "sp":
		r.checksum = forkFold(0, 4096, nil, func(i int) uint64 {
			return spin(uint64(i+1), 4096)
		})
	case "a2a":
		r.checksum = forkFold(0, 16, nil, func(p int) uint64 {
			return forkFold(0, 256, nil, func(j int) uint64 {
				return spin(uint64(p*1000+j+1), 4096)
			})
		})
	default:
		usage()
	}
	r.span = start.end()
	return r
}
