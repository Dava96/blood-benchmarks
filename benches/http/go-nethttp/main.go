package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"strconv"
	"sync"
)

const (
	fnvOffset uint64 = 14695981039346656037
	fnvPrime  uint64 = 1099511628211
)

var plaintextBody = []byte("Hello, World!")

type message struct {
	Message string `json:"message"`
}

type userPost struct {
	User string `json:"user"`
	Post string `json:"post"`
}

type pooledEncoder struct {
	buf *bytes.Buffer
	enc *json.Encoder
}

var encPool = sync.Pool{
	New: func() any {
		b := bytes.NewBuffer(make([]byte, 0, 128))
		e := json.NewEncoder(b)
		e.SetEscapeHTML(false)
		return &pooledEncoder{buf: b, enc: e}
	},
}

func writeJSON(w http.ResponseWriter, r *http.Request, v any) {
	pe := encPool.Get().(*pooledEncoder)
	pe.buf.Reset()
	_ = pe.enc.Encode(v)
	b := pe.buf.Bytes()
	if len(b) > 0 && b[len(b)-1] == '\n' {
		b = b[:len(b)-1]
	}
	h := w.Header()
	h.Set("Server", "go")
	h.Set("Content-Type", "application/json")
	h.Set("Content-Length", strconv.Itoa(len(b)))
	w.WriteHeader(http.StatusOK)
	if r.Method != http.MethodHead {
		_, _ = w.Write(b)
	}
	encPool.Put(pe)
}

func buildMux() *http.ServeMux {
	mux := http.NewServeMux()
	mux.HandleFunc("GET /plaintext", func(w http.ResponseWriter, r *http.Request) {
		h := w.Header()
		h.Set("Server", "go")
		h.Set("Content-Type", "text/plain")
		h.Set("Content-Length", "13")
		w.WriteHeader(http.StatusOK)
		if r.Method != http.MethodHead {
			_, _ = w.Write(plaintextBody)
		}
	})
	mux.HandleFunc("GET /json", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, r, message{Message: "Hello, World!"})
	})
	mux.HandleFunc("GET /users/{id}/posts/{pid}", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, r, userPost{User: r.PathValue("id"), Post: r.PathValue("pid")})
	})
	return mux
}

func cmdServe() int {
	port := "18080"
	if len(os.Args) >= 3 {
		port = os.Args[2]
	}
	srv := &http.Server{
		Addr:    "127.0.0.1:" + port,
		Handler: buildMux(),
	}
	if err := srv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	return 0
}

type statusRecorder struct {
	hdr  http.Header
	code int
}

func (s *statusRecorder) Header() http.Header {
	if s.hdr == nil {
		s.hdr = make(http.Header)
	}
	return s.hdr
}
func (s *statusRecorder) Write(p []byte) (int, error) { return len(p), nil }
func (s *statusRecorder) WriteHeader(c int)           { s.code = c }

func fnvByte(h uint64, b byte) uint64 {
	return (h ^ uint64(b)) * fnvPrime
}

func fnvStr(h uint64, s string) uint64 {
	for i := 0; i < len(s); i++ {
		h = (h ^ uint64(s[i])) * fnvPrime
	}
	return h
}

func cmdParse() int {
	if len(os.Args) < 4 {
		fmt.Fprintln(os.Stderr, "usage: httpbench-nethttp parse <corpus.bin> <iters>")
		return 2
	}
	data, err := os.ReadFile(os.Args[2])
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	iters, err := strconv.Atoi(os.Args[3])
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 2
	}
	var okCount, r0, r1, r2, nf, wm, hdrs uint64
	hash := fnvOffset

	mux := http.NewServeMux()
	mux.HandleFunc("GET /plaintext", func(w http.ResponseWriter, r *http.Request) {
		r0++
	})
	mux.HandleFunc("GET /json", func(w http.ResponseWriter, r *http.Request) {
		r1++
	})
	mux.HandleFunc("GET /users/{id}/posts/{pid}", func(w http.ResponseWriter, r *http.Request) {
		r2++
		hash = fnvStr(hash, r.PathValue("id"))
		hash = fnvByte(hash, '/')
		hash = fnvStr(hash, r.PathValue("pid"))
		hash = fnvByte(hash, '\n')
	})

	br := bytes.NewReader(nil)
	bufr := bufio.NewReaderSize(br, 4096)
	var rec statusRecorder

	for it := 0; it < iters; it++ {
		pos := 0
		for pos+4 <= len(data) {
			rlen := int(binary.LittleEndian.Uint32(data[pos : pos+4]))
			pos += 4
			if pos+rlen > len(data) {
				break
			}
			br.Reset(data[pos : pos+rlen])
			bufr.Reset(br)
			pos += rlen
			req, err := http.ReadRequest(bufr)
			if err != nil {
				if err == io.EOF {
					continue
				}
				continue
			}
			okCount++
			for _, vs := range req.Header {
				hdrs += uint64(len(vs))
			}
			if req.Host != "" {
				hdrs++
			}
			rec.code = 200
			if rec.hdr != nil {
				clear(rec.hdr)
			}
			mux.ServeHTTP(&rec, req)
			if rec.code == http.StatusNotFound {
				nf++
			} else if rec.code == http.StatusMethodNotAllowed {
				wm++
			}
		}
	}
	fmt.Printf("ok=%d r0=%d r1=%d r2=%d nf=%d wm=%d hdrs=%d hash=%016x\n",
		okCount, r0, r1, r2, nf, wm, hdrs, hash)
	return 0
}

func main() {
	sub := "serve"
	if len(os.Args) >= 2 {
		sub = os.Args[1]
	}
	switch sub {
	case "serve":
		os.Exit(cmdServe())
	case "parse":
		os.Exit(cmdParse())
	default:
		fmt.Fprintln(os.Stderr, "usage: httpbench-nethttp <serve [port] | parse <corpus> <iters>>")
		os.Exit(2)
	}
}