package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"math"
	"math/bits"
	"os"
	"strconv"
	"strings"

	"google.golang.org/protobuf/proto"
	"proto-bench/pb"
)

const (
	seed      uint64 = 0x50524f544f5f4231
	seedLong  uint64 = 0x50524f544f5f4c31
	fnvOffset uint64 = 0xcbf29ce484222325
)

func nextU64(state *uint64) uint64 {
	*state += 0x9e3779b97f4a7c15
	z := *state
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9
	z = (z ^ (z >> 27)) * 0x94d049bb133111eb
	return z ^ (z >> 31)
}

var (
	services = []string{"gateway", "auth-svc", "billing", "ingest-v2", "search", "indexer", "notify", "scheduler"}
	hosts    = []string{"node-01.us-east", "node-02.us-east", "node-03.us-west", "node-04.eu-west", "node-05.eu-cent", "node-06.ap-east", "node-07.ap-south", "node-08.sa-east"}
	regions  = []string{"us-east-1", "us-west-2", "eu-west-1", "ap-northeast-1"}
	loggers  = []string{"http.server", "grpc.dispatch", "sql.pool", "cache.lru", "worker.queue", "tls.handshake", "auth.jwt", "metrics.flush"}
	messages = []string{
		"request completed",
		"upstream retry scheduled after backoff",
		"cache miss, loaded record from primary",
		"token verified for session",
		"",
		"query latency 42μs (café)",
		"batch flush ✓ committed",
		"connection reset by peer while streaming",
	}
	attrKeys = []string{"http.method", "http.route", "user.tier", "req.id", "db.system", "rpc.service", "env", "retry.count"}
	attrVals = []string{"GET", "POST", "/v1/items", "pro", "postgres", "telemetry.Ingest", "prod", ""}
	tagsPool = []string{"edge", "canary", "v2", "internal", "tls", "grpc", "fast-path", "audit"}

	longServices = [4]string{
		"prod.edge.telemetry-gateway-service-v2",
		"prod.core.authentication-verifier-svc",
		"prod.fin.billing-ledger-processor-v3",
		"prod.data.stream-ingestion-pipeline-v4",
	}
	longHosts = [4]string{
		"compute-worker-001.az-a.us-east-1.internal.example",
		"compute-worker-002.az-b.us-west-2.internal.example",
		"compute-worker-003.az-c.eu-west-1.internal.example",
		"compute-worker-004.az-a.ap-northeast-1.example",
	}
	longRegions = [4]string{
		"cloud-region-north-america-us-east-1a",
		"cloud-region-north-america-us-west-2b",
		"cloud-region-europe-central-eu-west-1c",
		"cloud-region-asia-pacific-ap-northeast-1",
	}
	longLoggers = [4]string{
		"org.telemetry.http.server.request_handler",
		"org.telemetry.grpc.dispatch.unary_invoker",
		"org.telemetry.storage.sql.connection_pool",
		"org.telemetry.pipeline.batch.flush_worker",
	}
	longMessages = [4]string{
		"completed downstream rpc call within deadline budget and emitted span",
		"scheduled exponential backoff retry after transient upstream timeout",
		"verified bearer token signature and refreshed session cache entry ✓",
		"flushed telemetry window latency 42μs for tenant café-eu-west-01",
	}
	longAttrKeys = [4]string{
		"telemetry.http.request.route.template",
		"telemetry.rpc.grpc.service.full_name",
		"telemetry.database.statement.cluster",
		"telemetry.deployment.environment.tier",
	}
	longAttrVals = [4]string{
		"/api/v2/organizations/items/collections",
		"acme.telemetry.v2.IngestLogBatchService",
		"postgres-primary-cluster-01.production",
		"enterprise-dedicated-production-canary",
	}
	longTags = [4]string{
		"routing-tier:public-edge-ingress",
		"release-channel:canary-rollout-02",
		"transport-security:mtls-strict-v13",
		"observability-class:audit-retained",
	}
)

func pick(idx uint64, shortPool []string, longPool *[4]string, longMode bool) string {
	var s string
	if longMode {
		s = longPool[idx&3]
	} else {
		s = shortPool[idx&uint64(len(shortPool)-1)]
	}
	return strings.Clone(s)
}

func generateBatch(count uint64, longMode bool) *pb.LogBatch {
	st := seed
	if longMode {
		st = seedLong
	}
	records := make([]*pb.LogRecord, 0, count)
	for i := uint64(0); i < count; i++ {
		var seqID uint64
		if (i & 15) != 0 {
			seqID = i + 1
		}
		r1 := nextU64(&st)
		timestampNS := uint64(1766200000000000000) + (r1 & 0x00ffffffffff)
		r2 := nextU64(&st)
		var clockDelta int64
		switch r2 & 7 {
		case 0:
			clockDelta = 0
		case 1, 2:
			clockDelta = int64((r2 >> 3) & 0x3f)
		case 3, 4:
			clockDelta = -int64(((r2 >> 3) & 0x3f) + 1)
		case 5:
			clockDelta = int64((r2 >> 3) & 0xffffffff)
		case 6:
			clockDelta = -int64(((r2 >> 3) & 0xffffffff) + 1)
		default:
			clockDelta = -int64((r2 >> 3) & 0x00ffffffffffffff)
		}
		traceHi := nextU64(&st)
		traceLo := nextU64(&st)
		r3 := nextU64(&st)
		var flags uint32
		if (r3 & 3) != 0 {
			flags = uint32(r3 >> 8)
		}
		severity := pb.Severity(r3 % 6)
		r4 := nextU64(&st)
		var statusCode int32
		switch r4 & 7 {
		case 0:
			statusCode = 0
		case 1, 2, 3:
			statusCode = 200
		case 4:
			statusCode = 201
		case 5:
			statusCode = 404
		case 6:
			statusCode = 500
		default:
			statusCode = -(int32((r4>>8)&15) + 1)
		}
		sampled := (r4 & 16) != 0
		logger := pick(r4>>5, loggers, &longLoggers, longMode)
		message := pick(r4>>8, messages, &longMessages, longMode)

		r5 := nextU64(&st)
		var payloadLen uint64
		if longMode {
			payloadLen = 48 + ((r5 >> 3) & 63)
		} else if (r5 & 7) != 0 {
			payloadLen = 8 + ((r5 >> 3) & 31)
		}
		payload := make([]byte, payloadLen)
		for j := uint64(0); j < payloadLen; j++ {
			payload[j] = byte((r5 ^ (j * 0x9e3779b97f4a7c15)) >> ((j & 7) * 8))
		}

		r6 := nextU64(&st)
		nBuckets := r6 & 15
		if longMode {
			nBuckets = 8 + (r6 & 31)
		}
		buckets := make([]int32, nBuckets)
		for j := uint64(0); j < nBuckets; j++ {
			rv := nextU64(&st)
			if (rv & 15) == 0 {
				buckets[j] = -(int32((rv>>4)&31) + 1)
			} else if (rv & 3) == 0 {
				buckets[j] = int32((rv >> 4) & 0x3fff)
			} else {
				buckets[j] = int32((rv >> 4) & 127)
			}
		}

		nMetrics := (r6 >> 4) & 7
		if longMode {
			nMetrics = 4 + ((r6 >> 5) & 15)
		}
		metrics := make([]float64, nMetrics)
		for j := uint64(0); j < nMetrics; j++ {
			rv := nextU64(&st)
			if (rv & 15) == 0 {
				metrics[j] = 0
			} else {
				sign := (rv & 1) << 63
				exp := (1020 + ((rv >> 1) & 15)) << 52
				mant := (rv >> 5) & 0x000fffffffffffff
				metrics[j] = math.Float64frombits(sign | exp | mant)
			}
		}

		r7 := nextU64(&st)
		var src *pb.Source
		if longMode || (r7%10) != 0 {
			src = &pb.Source{
				Service: pick(r7>>4, services, &longServices, longMode),
				Host:    pick(r7>>7, hosts, &longHosts, longMode),
				Pid:     1000 + int32((r7>>10)&32767),
				Port:    8000 + uint32((r7>>25)&1023),
				Region:  pick(r7>>35, regions, &longRegions, longMode),
			}
		}

		nAttrs := (r7 >> 37) % 5
		if longMode {
			nAttrs = 2 + ((r7 >> 37) % 3)
		}
		attrs := make([]*pb.KeyValue, nAttrs)
		for j := uint64(0); j < nAttrs; j++ {
			ra := nextU64(&st)
			var nv int64
			if (ra & 64) != 0 {
				nv = int64((ra>>7)&0xfffff) - 50000
			}
			attrs[j] = &pb.KeyValue{
				Key:         pick(ra, attrKeys, &longAttrKeys, longMode),
				Value:       pick(ra>>3, attrVals, &longAttrVals, longMode),
				NumValue:    nv,
				IsSensitive: (ra & 128) != 0,
			}
		}

		nTags := (r7 >> 40) & 3
		if longMode {
			nTags = 1 + ((r7 >> 40) & 3)
		}
		tags := make([]string, nTags)
		for j := uint64(0); j < nTags; j++ {
			tags[j] = pick(r7>>(42+j*3), tagsPool, &longTags, longMode)
		}

		records = append(records, &pb.LogRecord{
			SeqId:        seqID,
			TimestampNs:  timestampNS,
			ClockDeltaNs: clockDelta,
			TraceIdHi:    traceHi,
			TraceIdLo:    traceLo,
			Flags:        flags,
			Severity:     severity,
			StatusCode:   statusCode,
			Sampled:      sampled,
			Logger:       logger,
			Message:      message,
			Payload:      payload,
			Buckets:      buckets,
			Metrics:      metrics,
			Source:       src,
			Attrs:        attrs,
			Tags:         tags,
		})
	}
	batchID := uint64(20261220001)
	collector := strings.Clone("otel-collector-01")
	if longMode {
		batchID = 20261220002
		collector = strings.Clone("opentelemetry-collector-gateway-prod-01")
	}
	return &pb.LogBatch{
		BatchId:   batchID,
		Collector: collector,
		Records:   records,
	}
}

func mix(h, v uint64) uint64 {
	x := h ^ v
	return bits.RotateLeft64(x, 13)*0x9e3779b97f4a7c15 ^ (x >> 7)
}

func mixStr(h uint64, s string, full bool) uint64 {
	n := len(s)
	acc := mix(h, uint64(n))
	if full {
		for i := 0; i < n; i++ {
			acc = mix(acc, uint64(s[i]))
		}
	} else if n > 0 {
		acc = mix(acc, uint64(s[0]))
		acc = mix(acc, uint64(s[n>>1]))
		acc = mix(acc, uint64(s[n-1]))
	}
	return acc
}

func mixBytes(h uint64, bs []byte, full bool) uint64 {
	n := len(bs)
	acc := mix(h, uint64(n))
	if full {
		for i := 0; i < n; i++ {
			acc = mix(acc, uint64(bs[i]))
		}
	} else if n > 0 {
		acc = mix(acc, uint64(bs[0]))
		acc = mix(acc, uint64(bs[n>>1]))
		acc = mix(acc, uint64(bs[n-1]))
	}
	return acc
}

func checksumBatch(b *pb.LogBatch, full bool) uint64 {
	h := fnvOffset
	h = mix(h, b.BatchId)
	h = mixStr(h, b.Collector, full)
	h = mix(h, uint64(len(b.Records)))
	for _, r := range b.Records {
		h = mix(h, r.SeqId)
		h = mix(h, r.TimestampNs)
		h = mix(h, uint64(r.ClockDeltaNs))
		h = mix(h, r.TraceIdHi)
		h = mix(h, r.TraceIdLo)
		h = mix(h, uint64(r.Flags))
		h = mix(h, uint64(uint32(r.Severity)))
		h = mix(h, uint64(uint32(r.StatusCode)))
		if r.Sampled {
			h = mix(h, 1)
		} else {
			h = mix(h, 0)
		}
		h = mixStr(h, r.Logger, full)
		h = mixStr(h, r.Message, full)
		h = mixBytes(h, r.Payload, full)
		h = mix(h, uint64(len(r.Buckets)))
		for _, v := range r.Buckets {
			h = mix(h, uint64(uint32(v)))
		}
		h = mix(h, uint64(len(r.Metrics)))
		for _, v := range r.Metrics {
			h = mix(h, math.Float64bits(v))
		}
		if r.Source != nil {
			h = mix(h, 1)
			h = mixStr(h, r.Source.Service, full)
			h = mixStr(h, r.Source.Host, full)
			h = mix(h, uint64(uint32(r.Source.Pid)))
			h = mix(h, uint64(r.Source.Port))
			h = mixStr(h, r.Source.Region, full)
		} else {
			h = mix(h, 0)
		}
		h = mix(h, uint64(len(r.Attrs)))
		for _, a := range r.Attrs {
			h = mixStr(h, a.Key, full)
			h = mixStr(h, a.Value, full)
			h = mix(h, uint64(a.NumValue))
			if a.IsSensitive {
				h = mix(h, 1)
			} else {
				h = mix(h, 0)
			}
		}
		h = mix(h, uint64(len(r.Tags)))
		for _, t := range r.Tags {
			h = mixStr(h, t, full)
		}
	}
	return h
}

func checksumWireFast(buf []byte) uint64 {
	n := len(buf)
	h := mix(fnvOffset, uint64(n))
	if n >= 8 {
		span := n - 8
		for i := 0; i < 16; i++ {
			pos := (i * span) / 15
			h = mix(h, binary.LittleEndian.Uint64(buf[pos:pos+8]))
		}
		return h
	}
	return mixBytes(fnvOffset, buf, true)
}

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

func main() {
	args := os.Args[1:]
	if len(args) == 0 {
		fmt.Fprintln(os.Stderr, "usage: proto-bench-go <dump|dump-long|verify|decode|encode|encode-fresh|encode-long|roundtrip> ...")
		os.Exit(2)
	}
	switch args[0] {
	case "dump", "dump-long":
		if len(args) != 3 {
			os.Exit(2)
		}
		longMode := args[0] == "dump-long"
		count, err := strconv.ParseUint(args[1], 10, 64)
		must(err)
		batch := generateBatch(count, longMode)
		wire, err := proto.Marshal(batch)
		must(err)
		if args[2] == "-" {
			_, err = os.Stdout.Write(wire)
			must(err)
		} else {
			must(os.WriteFile(args[2], wire, 0644))
		}
	case "verify":
		if len(args) != 2 {
			os.Exit(2)
		}
		data, err := os.ReadFile(args[1])
		must(err)
		batch := &pb.LogBatch{}
		must(proto.Unmarshal(data, batch))
		ck := checksumBatch(batch, true)
		wire, err := proto.Marshal(batch)
		must(err)
		if !bytes.Equal(wire, data) {
			fmt.Fprintf(os.Stderr, "roundtrip mismatch: in=%d out=%d\n", len(data), len(wire))
			os.Exit(1)
		}
		fmt.Printf("ok mode=verify records=%d bytes=%d checksum=%016x rt_eq=1\n", len(batch.Records), len(data), ck)
	case "decode":
		if len(args) != 3 {
			os.Exit(2)
		}
		data, err := os.ReadFile(args[1])
		must(err)
		iters, err := strconv.ParseUint(args[2], 10, 64)
		must(err)
		acc := fnvOffset
		nRec := 0
		for i := uint64(0); i < iters; i++ {
			batch := &pb.LogBatch{}
			must(proto.Unmarshal(data, batch))
			nRec = len(batch.Records)
			acc = mix(acc, checksumBatch(batch, false))
		}
		fmt.Printf("ok mode=decode records=%d iters=%d bytes=%d checksum=%016x\n", nRec, iters, len(data), acc)
	case "encode", "encode-long":
		if len(args) != 3 {
			os.Exit(2)
		}
		longMode := args[0] == "encode-long"
		count, err := strconv.ParseUint(args[1], 10, 64)
		must(err)
		iters, err := strconv.ParseUint(args[2], 10, 64)
		must(err)
		batch := generateBatch(count, longMode)
		opts := proto.MarshalOptions{}
		var buf []byte
		acc := fnvOffset
		lastLen := 0
		for i := uint64(0); i < iters; i++ {
			buf, err = opts.MarshalAppend(buf[:0], batch)
			must(err)
			lastLen = len(buf)
			acc = mix(acc, checksumWireFast(buf))
		}
		fmt.Printf("ok mode=%s records=%d iters=%d bytes=%d checksum=%016x\n", args[0], count, iters, lastLen, acc)
	case "encode-fresh":
		if len(args) != 3 {
			os.Exit(2)
		}
		count, err := strconv.ParseUint(args[1], 10, 64)
		must(err)
		iters, err := strconv.ParseUint(args[2], 10, 64)
		must(err)
		batch := generateBatch(count, false)
		acc := fnvOffset
		lastLen := 0
		for i := uint64(0); i < iters; i++ {
			wire, err := proto.Marshal(batch)
			must(err)
			lastLen = len(wire)
			acc = mix(acc, checksumWireFast(wire))
		}
		fmt.Printf("ok mode=encode-fresh records=%d iters=%d bytes=%d checksum=%016x\n", count, iters, lastLen, acc)
	case "roundtrip":
		if len(args) != 3 {
			os.Exit(2)
		}
		data, err := os.ReadFile(args[1])
		must(err)
		iters, err := strconv.ParseUint(args[2], 10, 64)
		must(err)
		opts := proto.MarshalOptions{}
		var buf []byte
		acc := fnvOffset
		nRec := 0
		for i := uint64(0); i < iters; i++ {
			batch := &pb.LogBatch{}
			must(proto.Unmarshal(data, batch))
			nRec = len(batch.Records)
			buf, err = opts.MarshalAppend(buf[:0], batch)
			must(err)
			acc = mix(acc, checksumWireFast(buf))
		}
		if !bytes.Equal(buf, data) {
			fmt.Fprintln(os.Stderr, "roundtrip mismatch")
			os.Exit(1)
		}
		fmt.Printf("ok mode=roundtrip records=%d iters=%d bytes=%d checksum=%016x rt_eq=1\n", nRec, iters, len(data), acc)
	default:
		fmt.Fprintf(os.Stderr, "unknown command or wrong arg count: %s\n", args[0])
		os.Exit(2)
	}
}