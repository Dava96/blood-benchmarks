// Head-to-head in-memory batch search harness against upstream github.com/sourcegraph/zoekt.
// Build from the cloned zoekt repository root:
//   GOAMD64=v3 go build -o zoekt-batch /path/to/benches/zoekt/go/batch.go
package main

import (
	"bufio"
	"context"
	"flag"
	"fmt"
	"io"
	"log"
	"os"
	"sort"
	"strings"

	"github.com/sourcegraph/zoekt"
	"github.com/sourcegraph/zoekt/query"
	"github.com/sourcegraph/zoekt/search"
)

const (
	fnvOffset64 uint64 = 14695981039346656037
	fnvPrime64  uint64 = 1099511628211
)

func fnvStr(h uint64, s string) uint64 {
	for i := 0; i < len(s); i++ {
		h ^= uint64(s[i])
		h *= fnvPrime64
	}
	return h
}

func fnvByte(h uint64, b byte) uint64 {
	h ^= uint64(b)
	h *= fnvPrime64
	return h
}

func fnvU32Dec(h uint64, v uint32) uint64 {
	if v == 0 {
		return fnvByte(h, '0')
	}
	var buf [10]byte
	n := 0
	for v > 0 {
		buf[n] = byte('0' + v%10)
		v /= 10
		n++
	}
	for i := n - 1; i >= 0; i-- {
		h = fnvByte(h, buf[i])
	}
	return h
}

func splitmix64(x uint64) uint64 {
	z := x + 0x9e3779b97f4a7c15
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

func main() {
	indexDir := flag.String("index_dir", "", "directory containing .zoekt shards")
	queryFile := flag.String("queries", "", "path to queries file (one query per line)")
	repeat := flag.Int("repeat", 1, "number of batch repetitions")
	dumpFiles := flag.Bool("dump-files", false, "print sorted matching repo/file per query")
	dumpLines := flag.Bool("dump-lines", false, "print sorted matching repo/file:line per query")
	flag.Parse()

	if *indexDir == "" || *queryFile == "" {
		log.Fatalf("usage: zoekt-batch -index_dir <dir> -queries <file> [-repeat N]")
	}
	if *repeat < 1 {
		*repeat = 1
	}
	log.SetOutput(io.Discard)

	f, err := os.Open(*queryFile)
	if err != nil {
		log.Fatalf("open queries: %v", err)
	}
	var queries []string
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if line != "" && !strings.HasPrefix(line, "#") {
			queries = append(queries, line)
		}
	}
	f.Close()
	if err := sc.Err(); err != nil {
		log.Fatalf("scan queries: %v", err)
	}

	searcher, err := search.NewDirectorySearcher(*indexDir)
	if err != nil {
		log.Fatalf("NewDirectorySearcher: %v", err)
	}
	defer searcher.Close()

	ctx := context.Background()
	opts := &zoekt.SearchOptions{
		ShardMaxMatchCount: 10_000_000,
		TotalMaxMatchCount: 10_000_000,
	}

	w := bufio.NewWriterSize(os.Stdout, 64*1024)
	defer w.Flush()

	if *dumpFiles || *dumpLines {
		for qi, raw := range queries {
			q, err := query.Parse(raw)
			if err != nil {
				log.Fatalf("parse query %d %q: %v", qi, raw, err)
			}
			q = query.Simplify(query.Map(q, query.ExpandFileContent))
			res, err := searcher.Search(ctx, q, opts)
			if err != nil {
				log.Fatalf("search query %d %q: %v", qi, raw, err)
			}
			fmt.Fprintf(w, "=== Q %d %s ===\n", qi, raw)
			sort.Slice(res.Files, func(i, j int) bool {
				if res.Files[i].Repository != res.Files[j].Repository {
					return res.Files[i].Repository < res.Files[j].Repository
				}
				return res.Files[i].FileName < res.Files[j].FileName
			})
			for _, fm := range res.Files {
				if *dumpFiles {
					fmt.Fprintf(w, "%s/%s\n", fm.Repository, fm.FileName)
				} else {
					lines := make([]int, 0, len(fm.LineMatches))
					for _, lm := range fm.LineMatches {
						lines = append(lines, lm.LineNumber)
					}
					sort.Ints(lines)
					if len(lines) == 0 {
						lines = append(lines, 0)
					}
					prev := -1
					for _, ln := range lines {
						if ln == prev {
							continue
						}
						prev = ln
						fmt.Fprintf(w, "%s/%s:%d\n", fm.Repository, fm.FileName, ln)
					}
				}
			}
		}
		return
	}

	qFiles := make([]int, len(queries))
	qLines := make([]int, len(queries))
	qCsum := make([]uint64, len(queries))

	for rep := 0; rep < *repeat; rep++ {
		for qi, raw := range queries {
			q, err := query.Parse(raw)
			if err != nil {
				log.Fatalf("parse query %d %q: %v", qi, raw, err)
			}
			q = query.Simplify(query.Map(q, query.ExpandFileContent))
			res, err := searcher.Search(ctx, q, opts)
			if err != nil {
				log.Fatalf("search query %d %q: %v", qi, raw, err)
			}
			var csum uint64
			totalLines := 0
			for i := range res.Files {
				fm := &res.Files[i]
				hBase := fnvOffset64
				hBase = fnvStr(hBase, fm.Repository)
				hBase = fnvByte(hBase, '/')
				hBase = fnvStr(hBase, fm.FileName)
				hBase = fnvByte(hBase, ':')
				if len(fm.LineMatches) == 0 {
					csum += splitmix64(fnvU32Dec(hBase, 0))
					totalLines++
					continue
				}
				for j := range fm.LineMatches {
					ln := uint32(fm.LineMatches[j].LineNumber)
					csum += splitmix64(fnvU32Dec(hBase, ln))
					totalLines++
				}
			}
			if rep == 0 {
				qFiles[qi] = len(res.Files)
				qLines[qi] = totalLines
				qCsum[qi] = csum
			} else if qCsum[qi] != csum || qFiles[qi] != len(res.Files) {
				log.Fatalf("non-deterministic checksum on query %d", qi)
			}
		}
	}

	for qi, raw := range queries {
		fmt.Fprintf(w, "%d\t%d\t%d\t%016x\t%s\n", qi, qFiles[qi], qLines[qi], qCsum[qi], raw)
	}
}