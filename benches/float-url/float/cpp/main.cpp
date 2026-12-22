#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sys/stat.h>

#ifdef USE_FAST_FLOAT
#include "fast_float/fast_float.h"
#endif

struct FreeDeleter {
    void operator()(char* p) const noexcept { std::free(p); }
};
using CharBuf = std::unique_ptr<char, FreeDeleter>;

static bool read_file(const char* path, CharBuf& out, size_t& out_len) {
    FILE* f = std::fopen(path, "rb");
    if (!f) {
        std::perror(path);
        return false;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0) {
        std::perror("fstat");
        std::fclose(f);
        return false;
    }
    size_t sz = static_cast<size_t>(st.st_size);
    // Uninitialized allocation (no duplicate memset before fread) + trailing NUL for strtod.
    char* raw = static_cast<char*>(std::malloc(sz + 1));
    if (!raw) {
        std::fprintf(stderr, "out of memory (%zu bytes)\n", sz + 1);
        std::fclose(f);
        return false;
    }
    size_t got = 0;
    while (got < sz) {
        size_t n = std::fread(raw + got, 1, sz - got, f);
        if (n == 0) break;
        got += n;
    }
    std::fclose(f);
    raw[got] = '\0';
    out.reset(raw);
    out_len = got;
    return true;
}

static bool parse_u64_arg(const char* s, uint64_t& out) {
    if (!s || *s == '\0' || *s == '-') return false;
    char* ep = nullptr;
    unsigned long long v = std::strtoull(s, &ep, 10);
    if (!ep || *ep != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

int main(int argc, char** argv) {
    bool parse_only = false;
    uint64_t iters = 1;
    const char* path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--parse-only") == 0) {
            parse_only = true;
        } else if (std::strcmp(argv[i], "--iters") == 0) {
            if (i + 1 >= argc || !parse_u64_arg(argv[i + 1], iters) || iters == 0) {
                std::fprintf(stderr, "error: --iters requires a positive integer\n");
                return 2;
            }
            ++i;
        } else if (!path) {
            path = argv[i];
        } else {
            std::fprintf(stderr, "usage: %s [--parse-only] [--iters N] <file>\n", argv[0]);
            return 2;
        }
    }
    if (!path) {
        std::fprintf(stderr, "usage: %s [--parse-only] [--iters N] <file>\n", argv[0]);
        return 2;
    }
    CharBuf data;
    size_t data_len = 0;
    if (!read_file(path, data, data_len)) return 1;

    const char* const base = data.get();
    const char* volatile vbase = base;
    uint64_t count = 0;
    uint64_t xsum = 0;
    uint64_t wsum = 0;
    uint64_t errs = 0;

    auto t0 = parse_only ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    for (uint64_t it = 0; it < iters; ++it) {
        const char* p = const_cast<const char*>(vbase);
        const char* const end = p + data_len;
#if defined(USE_FAST_FLOAT) && defined(FAST_FLOAT_STREAM)
        while (p < end) {
            if (*p == '\n' || *p == '\r') {
                ++p;
                continue;
            }
            double v = 0.0;
            auto res = fast_float::from_chars(p, end, v);
            if (res.ec != std::errc{}) {
                ++errs;
                const void* nl = std::memchr(p, '\n', static_cast<size_t>(end - p));
                p = nl ? static_cast<const char*>(nl) + 1 : end;
                continue;
            }
            uint64_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            xsum ^= bits;
            wsum += bits;
            ++count;
            p = res.ptr;
            if (p < end && *p == '\r') ++p;
            if (p < end && *p == '\n') ++p;
        }
#elif defined(USE_FAST_FLOAT)
        while (p < end) {
            const void* nl = std::memchr(p, '\n', static_cast<size_t>(end - p));
            const char* line_end = nl ? static_cast<const char*>(nl) : end;
            const char* trim_end = (line_end > p && line_end[-1] == '\r') ? line_end - 1 : line_end;
            if (trim_end > p) {
                double v = 0.0;
                auto res = fast_float::from_chars(p, trim_end, v);
                if (res.ec != std::errc{} || res.ptr != trim_end) {
                    ++errs;
                } else {
                    uint64_t bits = 0;
                    std::memcpy(&bits, &v, sizeof(bits));
                    xsum ^= bits;
                    wsum += bits;
                    ++count;
                }
            }
            p = nl ? line_end + 1 : end;
        }
#else
        // libc strtod (buffer is NUL-terminated at data_len).
        while (p < end) {
            const void* nl = std::memchr(p, '\n', static_cast<size_t>(end - p));
            const char* line_end = nl ? static_cast<const char*>(nl) : end;
            const char* trim_end = (line_end > p && line_end[-1] == '\r') ? line_end - 1 : line_end;
            if (trim_end > p) {
                char* ep = nullptr;
                double v = std::strtod(p, &ep);
                if (ep != trim_end) {
                    ++errs;
                } else {
                    uint64_t bits = 0;
                    std::memcpy(&bits, &v, sizeof(bits));
                    xsum ^= bits;
                    wsum += bits;
                    ++count;
                }
            }
            p = nl ? line_end + 1 : end;
        }
#endif
    }
    uint64_t dt_ns = 0;
    if (parse_only) {
        auto t1 = std::chrono::steady_clock::now();
        dt_ns = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }

    if (errs != 0) {
        std::fprintf(stderr, "float_bench: %" PRIu64 " parse errors\n", errs);
        return 1;
    }
    if (parse_only) {
        uint64_t tot_bytes = static_cast<uint64_t>(data_len) * iters;
        double ns_per = count > 0 ? static_cast<double>(dt_ns) / static_cast<double>(count) : 0.0;
        double mb_per_s = dt_ns > 0 ? (static_cast<double>(tot_bytes) / static_cast<double>(dt_ns)) * 1000.0 : 0.0;
        std::fprintf(stderr,
                     "parse_only iters=%" PRIu64 " floats=%" PRIu64 " bytes=%" PRIu64
                     " elapsed_ns=%" PRIu64 " ns_per_float=%.3f mb_per_s=%.2f\n",
                     iters, count, tot_bytes, dt_ns, ns_per, mb_per_s);
    }
    std::printf("count=%" PRIu64 " xor=%016" PRIx64 " sum=%016" PRIx64 "\n", count, xsum, wsum);
    return 0;
}
