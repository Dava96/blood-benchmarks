package main

import (
	"fmt"
	"os"
	"runtime"
	"strconv"
	"strings"
)

var workloads = map[string]struct {
	defaultArg string
	run        func(string) result
}{
	"s1":     {"128", s1},
	"s2":     {"bal:24", s2},
	"s3":     {"64:1:8", s3},
	"s4":     {"mpmc:64", s4},
	"s5":     {"200:3", s5},
	"s6":     {"99", s6},
	"r1":     {"256:8", r1},
	"r2":     {"64:4", r2},
	"r3":     {"4:15000000:16:50", r3},
	"r4":     {"50000", r4},
	"steady": {"4000:4", steady},
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: sched-bench <s1..s6|r1..r4|steady> <threads|auto> [arg]")
	os.Exit(2)
}

func number(text string) int {
	n, err := strconv.ParseUint(text, 10, 31)
	if err != nil {
		usage()
	}
	return int(n)
}

func numbers(arg string, count int) []int {
	parts := strings.Split(arg, ":")
	if len(parts) != count {
		usage()
	}
	values := make([]int, count)
	for i, part := range parts {
		values[i] = number(part)
	}
	return values
}

func main() {
	if len(os.Args) < 3 || len(os.Args) > 4 {
		usage()
	}
	name := os.Args[1]
	w, ok := workloads[name]
	if !ok {
		usage()
	}
	threads := 0
	if os.Args[2] != "auto" {
		threads = number(os.Args[2])
	}
	if _, set := os.LookupEnv("GOMAXPROCS"); !set && threads > 0 {
		runtime.GOMAXPROCS(threads)
	}
	var arg string
	if len(os.Args) == 4 {
		arg = os.Args[3]
	}
	params := arg
	if params == "" {
		params = w.defaultArg
	}
	r := w.run(params)
	fmt.Printf("RESULT workload=%s runtime=go threads=%d width=%d arg=%s"+
		" elapsed_ns=%d cpu_ns=%d idle_cpu_ns=%d ops=%d p50_ns=%d p99_ns=%d p999_ns=%d max_ns=%d checksum=%d\n",
		name, threads, runtime.GOMAXPROCS(0), arg, r.wall, r.cpu, r.idleCPU, r.ops, r.p50, r.p99, r.p999, r.max, r.checksum)
}
