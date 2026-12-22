package main

import (
	"fmt"
	"os"
	"regexp"
	"strconv"
	"unicode/utf8"
)

func main() {
	if len(os.Args) < 4 {
		fmt.Fprintln(os.Stderr, "usage: regex-bench-go <mode> <pattern> <file> [iters]")
		os.Exit(2)
	}
	mode := os.Args[1]
	pat := os.Args[2]
	path := os.Args[3]
	iters := uint64(1)
	if len(os.Args) >= 5 {
		v, err := strconv.ParseUint(os.Args[4], 10, 64)
		if err != nil {
			fmt.Fprintln(os.Stderr, "bad iters:", err)
			os.Exit(2)
		}
		iters = v
	}
	data, err := os.ReadFile(path)
	if err != nil {
		fmt.Fprintln(os.Stderr, "read error:", err)
		os.Exit(2)
	}
	if !utf8.Valid(data) {
		fmt.Fprintln(os.Stderr, "utf8 error")
		os.Exit(2)
	}
	re, err := regexp.Compile(pat)
	if err != nil {
		fmt.Fprintln(os.Stderr, "regex error:", err)
		os.Exit(2)
	}
	isMatch := mode == "is_match" || mode == "bytes_is_match"
	var totalCount, totalLo, totalHi uint64
	for i := uint64(0); i < iters; i++ {
		if isMatch {
			if re.Match(data) {
				totalCount++
			}
		} else {
			matches := re.FindAllIndex(data, -1)
			totalCount += uint64(len(matches))
			for _, m := range matches {
				totalLo += uint64(m[0])
				totalHi += uint64(m[1])
			}
		}
	}
	fmt.Printf("%d %d %d\n", totalCount, totalLo, totalHi)
}
