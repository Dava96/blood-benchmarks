#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <sys/stat.h>

#include "ada.h"

namespace {

constexpr uint64_t kFnvOffset = 0xcbf29ce484222325ULL;
constexpr uint64_t kFnvPrime = 0x00000100000001b3ULL;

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
    // Uninitialized allocation (no duplicate memset before fread).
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

inline uint64_t mix_u64(uint64_t h, uint64_t v) noexcept {
    return (h ^ v) * kFnvPrime;
}

// Length-framed 64-bit FNV-1a update over raw bytes (matches url/blood/main.blood).
inline uint64_t fnv_bytes(uint64_t h, std::string_view s) noexcept {
    h = (h ^ static_cast<uint64_t>(s.size())) * kFnvPrime;
    for (unsigned char c : s) {
        h = (h ^ static_cast<uint64_t>(c)) * kFnvPrime;
    }
    return h;
}

inline std::string_view strip_suffix(std::string_view s, char ch) noexcept {
    if (!s.empty() && s.back() == ch) s.remove_suffix(1);
    return s;
}

inline std::string_view strip_prefix(std::string_view s, char ch) noexcept {
    if (!s.empty() && s.front() == ch) s.remove_prefix(1);
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <file>\n", argv[0]);
        return 2;
    }
    CharBuf data;
    size_t data_len = 0;
    if (!read_file(argv[1], data, data_len)) return 1;

    const char* p = data.get();
    const char* const end = p + data_len;
    uint64_t count = 0;
    uint64_t h_scheme = kFnvOffset;
    uint64_t h_user = kFnvOffset;
    uint64_t h_pass = kFnvOffset;
    uint64_t h_host = kFnvOffset;
    uint64_t h_port = kFnvOffset;
    uint64_t h_path = kFnvOffset;
    uint64_t h_query = kFnvOffset;
    uint64_t h_frag = kFnvOffset;
    uint64_t errs = 0;

    while (p < end) {
        const void* nl = std::memchr(p, '\n', static_cast<size_t>(end - p));
        const char* line_end = nl ? static_cast<const char*>(nl) : end;
        const char* trim_end = (line_end > p && line_end[-1] == '\r') ? line_end - 1 : line_end;
        if (trim_end > p) {
            std::string_view sv(p, static_cast<size_t>(trim_end - p));
#ifdef USE_ADA_URL_SPLIT
            auto u = ada::parse<ada::url>(sv);
#else
            auto u = ada::parse<ada::url_aggregator>(sv);
#endif
            if (!u) {
                ++errs;
            } else {
                // Canonicalize to bare components matching url/blood/main.blood.
                // Bind getters by auto so ada::url (std::string) and ada::url_aggregator
                // (std::string_view) both keep storage alive without dangling views.
                const auto& proto = u->get_protocol();
                const auto& user = u->get_username();
                const auto& pass = u->get_password();
                const auto& host = u->get_hostname();
                const auto& port = u->get_port();
                const auto& path = u->get_pathname();
                const auto& search = u->get_search();
                const auto& hash = u->get_hash();

                h_scheme = fnv_bytes(h_scheme, strip_suffix(proto, ':'));
                h_user = fnv_bytes(h_user, user);
                h_pass = fnv_bytes(h_pass, pass);
                h_host = fnv_bytes(h_host, host);
                h_port = fnv_bytes(h_port, port);
                h_path = fnv_bytes(h_path, path);
                h_query = fnv_bytes(h_query, strip_prefix(search, '?'));
                h_frag = fnv_bytes(h_frag, strip_prefix(hash, '#'));
                ++count;
            }
        }
        p = nl ? line_end + 1 : end;
    }

    if (errs != 0) {
        std::fprintf(stderr, "url_bench: %" PRIu64 " parse errors\n", errs);
        return 1;
    }
    uint64_t combined = kFnvOffset;
    combined = mix_u64(combined, count);
    combined = mix_u64(combined, h_scheme);
    combined = mix_u64(combined, h_user);
    combined = mix_u64(combined, h_pass);
    combined = mix_u64(combined, h_host);
    combined = mix_u64(combined, h_port);
    combined = mix_u64(combined, h_path);
    combined = mix_u64(combined, h_query);
    combined = mix_u64(combined, h_frag);

    std::printf(
        "count=%" PRIu64
        " hash=%016" PRIx64
        " scheme=%016" PRIx64
        " user=%016" PRIx64
        " pass=%016" PRIx64
        " host=%016" PRIx64
        " port=%016" PRIx64
        " path=%016" PRIx64
        " query=%016" PRIx64
        " frag=%016" PRIx64 "\n",
        count, combined, h_scheme, h_user, h_pass, h_host, h_port, h_path, h_query, h_frag);
    return 0;
}
