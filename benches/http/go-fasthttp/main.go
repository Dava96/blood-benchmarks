package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"sync"

	"github.com/fasthttp/router"
	"github.com/valyala/fasthttp"
)

const (
	fnvOffset uint64 = 14695981039346656037
	fnvPrime  uint64 = 1099511628211
)

var (
	plaintextBody = []byte("Hello, World!")
	ctPlain       = []byte("text/plain")
	ctJSON        = []byte("application/json")
)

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

func writeJSON(ctx *fasthttp.RequestCtx, v any) {
	pe := encPool.Get().(*pooledEncoder)
	pe.buf.Reset()
	_ = pe.enc.Encode(v)
	b := pe.buf.Bytes()
	if len(b) > 0 && b[len(b)-1] == '\n' {
		b = b[:len(b)-1]
	}
	ctx.Response.Header.SetContentTypeBytes(ctJSON)
	ctx.SetStatusCode(fasthttp.StatusOK)
	if !ctx.IsHead() {
		_, _ = ctx.Write(b)
	} else {
		ctx.Response.Header.SetContentLength(len(b))
	}
	encPool.Put(pe)
}

func buildRouter() *router.Router {
	r := router.New()
	plain := func(ctx *fasthttp.RequestCtx) {
		ctx.Response.Header.SetContentTypeBytes(ctPlain)
		ctx.SetStatusCode(fasthttp.StatusOK)
		if !ctx.IsHead() {
			_, _ = ctx.Write(plaintextBody)
		} else {
			ctx.Response.Header.SetContentLength(len(plaintextBody))
		}
	}
	r.GET("/plaintext", plain)
	r.HEAD("/plaintext", plain)
	r.GET("/json", func(ctx *fasthttp.RequestCtx) {
		writeJSON(ctx, message{Message: "Hello, World!"})
	})
	r.GET("/users/{id}/posts/{pid}", func(ctx *fasthttp.RequestCtx) {
		id, _ := ctx.UserValue("id").(string)
		pid, _ := ctx.UserValue("pid").(string)
		writeJSON(ctx, userPost{User: id, Post: pid})
	})
	return r
}

func cmdServe() int {
	port := "18080"
	if len(os.Args) >= 3 {
		port = os.Args[2]
	}
	r := buildRouter()
	srv := &fasthttp.Server{
		Handler: r.Handler,
		Name:    "fasthttp",
	}
	if err := srv.ListenAndServe("127.0.0.1:" + port); err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	return 0
}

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
		fmt.Fprintln(os.Stderr, "usage: httpbench-fasthttp parse <corpus.bin> <iters>")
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

	r := router.New()
	r.GET("/plaintext", func(ctx *fasthttp.RequestCtx) { r0++ })
	r.GET("/json", func(ctx *fasthttp.RequestCtx) { r1++ })
	r.GET("/users/{id}/posts/{pid}", func(ctx *fasthttp.RequestCtx) {
		r2++
		id, _ := ctx.UserValue("id").(string)
		pid, _ := ctx.UserValue("pid").(string)
		hash = fnvStr(hash, id)
		hash = fnvByte(hash, '/')
		hash = fnvStr(hash, pid)
		hash = fnvByte(hash, '\n')
	})
	r.NotFound = func(ctx *fasthttp.RequestCtx) { nf++ }
	r.MethodNotAllowed = func(ctx *fasthttp.RequestCtx) { wm++ }

	br := bytes.NewReader(nil)
	bufr := bufio.NewReaderSize(br, 4096)
	var ctx fasthttp.RequestCtx

	for it := 0; it < iters; it++ {
		pos := 0
		for pos+4 <= len(data) {
			rlen := int(binary.LittleEndian.Uint32(data[pos : pos+4]))
			pos += 4
			if pos+rlen > len(data) {
				break
			}
			ctx.Request.Reset()
			br.Reset(data[pos : pos+rlen])
			bufr.Reset(br)
			pos += rlen
			if err := ctx.Request.Read(bufr); err != nil {
				continue
			}
			okCount++
			hdrs += uint64(ctx.Request.Header.Len())
			r.Handler(&ctx)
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
		fmt.Fprintln(os.Stderr, "usage: httpbench-fasthttp <serve [port] | parse <corpus> <iters>>")
		os.Exit(2)
	}
}