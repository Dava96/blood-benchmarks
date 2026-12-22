package main

import (
	"fmt"
	"math"
	"os"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/BurntSushi/toml"
)

type Stats struct {
	tables    uint64
	arrays    uint64
	strings   uint64
	ints      uint64
	floats    uint64
	bools     uint64
	trueCount uint64
	datetimes uint64
	keyBytes  uint64
	strBytes  uint64
	intSum    uint64
	floatBits uint64
	hash      uint64
}

func fnv1aStr(s string) uint64 {
	var h uint64 = 0xcbf29ce484222325
	for i := 0; i < len(s); i++ {
		h = (h ^ uint64(s[i])) * 0x100000001b3
	}
	return h
}

func splitmix64(z uint64) uint64 {
	z += 0x9e3779b97f4a7c15
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func walk(v any, depth uint64, st *Stats) error {
	switch x := v.(type) {
	case map[string]any:
		st.tables++
		dm := depth * 0x9e3779b97f4a7c15
		for k, val := range x {
			st.keyBytes += uint64(len(k))
			st.hash += splitmix64(fnv1aStr(k) ^ dm)
			if err := walk(val, depth+1, st); err != nil {
				return err
			}
		}
	case []map[string]any:
		st.arrays++
		for _, elem := range x {
			if err := walk(elem, depth+1, st); err != nil {
				return err
			}
		}
	case []any:
		st.arrays++
		for _, elem := range x {
			if err := walk(elem, depth+1, st); err != nil {
				return err
			}
		}
	case string:
		st.strings++
		st.strBytes += uint64(len(x))
		st.hash += splitmix64(fnv1aStr(x) ^ (depth * 0xbf58476d1ce4e5b9) ^ 1)
	case int64:
		st.ints++
		st.intSum += uint64(x)
	case float64:
		st.floats++
		var bits uint64
		if math.IsNaN(x) {
			bits = 0x7ff8000000000000
		} else if x == 0.0 {
			bits = 0
		} else {
			bits = math.Float64bits(x)
		}
		st.floatBits += bits
	case bool:
		st.bools++
		if x {
			st.trueCount++
		}
	case time.Time:
		st.datetimes++
	default:
		return fmt.Errorf("unexpected type %T", v)
	}
	return nil
}

func parseOne(data []byte, st *Stats) error {
	if !utf8.Valid(data) {
		return fmt.Errorf("invalid utf-8")
	}
	var root map[string]any
	if _, err := toml.Decode(string(data), &root); err != nil {
		return err
	}
	if root == nil {
		root = map[string]any{}
	}
	return walk(root, 0, st)
}

func printStats(files int, iters uint64, st *Stats) {
	if files > 0 {
		fmt.Printf("ok files=%d", files)
	} else {
		fmt.Print("ok")
	}
	fmt.Printf(
		" iters=%d tables=%d arrays=%d strings=%d ints=%d floats=%d bools=%d true=%d datetimes=%d key_bytes=%d str_bytes=%d int_sum=%016x float_bits=%016x hash=%016x\n",
		iters,
		st.tables,
		st.arrays,
		st.strings,
		st.ints,
		st.floats,
		st.bools,
		st.trueCount,
		st.datetimes,
		st.keyBytes,
		st.strBytes,
		st.intSum,
		st.floatBits,
		st.hash,
	)
}

func main() {
	if len(os.Args) < 3 {
		fmt.Fprintln(os.Stderr, "usage: gtoml <parse|parse-batch> <file> [iters]")
		os.Exit(2)
	}
	cmd := os.Args[1]
	var iters uint64 = 1
	if len(os.Args) >= 4 {
		n, err := strconv.ParseUint(os.Args[3], 10, 64)
		if err == nil {
			iters = n
		}
	}
	switch cmd {
	case "parse":
		data, err := os.ReadFile(os.Args[2])
		if err != nil {
			fmt.Fprintf(os.Stderr, "io error: %v\n", err)
			os.Exit(2)
		}
		var st Stats
		for i := uint64(0); i < iters; i++ {
			if err := parseOne(data, &st); err != nil {
				fmt.Fprintf(os.Stderr, "parse error: %v\n", err)
				os.Exit(1)
			}
		}
		printStats(0, iters, &st)
	case "parse-batch":
		raw, err := os.ReadFile(os.Args[2])
		if err != nil {
			fmt.Fprintf(os.Stderr, "io error: %v\n", err)
			os.Exit(2)
		}
		var paths []string
		for _, line := range strings.Split(string(raw), "\n") {
			line = strings.TrimRight(line, "\r")
			if line != "" {
				paths = append(paths, line)
			}
		}
		blobs := make([][]byte, 0, len(paths))
		for _, p := range paths {
			b, err := os.ReadFile(p)
			if err != nil {
				fmt.Fprintf(os.Stderr, "io error reading %s: %v\n", p, err)
				os.Exit(2)
			}
			blobs = append(blobs, b)
		}
		var st Stats
		for i := uint64(0); i < iters; i++ {
			for idx, b := range blobs {
				if err := parseOne(b, &st); err != nil {
					fmt.Fprintf(os.Stderr, "parse error in %s: %v\n", paths[idx], err)
					os.Exit(1)
				}
			}
		}
		printStats(len(blobs), iters, &st)
	default:
		fmt.Fprintf(os.Stderr, "unknown command: %s\n", cmd)
		os.Exit(2)
	}
}