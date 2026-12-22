use memchr::{memchr, memchr3};
use csv_maxopt::*;
#[cfg(target_arch = "x86_64")]
use std::arch::x86_64::*;

#[cfg(target_arch = "x86_64")]
#[cfg_attr(target_feature = "avx2", inline(always))]
#[cfg_attr(not(target_feature = "avx2"), target_feature(enable = "avx2"))]
unsafe fn mask64_delim(ptr: *const u8) -> u64 {
    let v0 = _mm256_loadu_si256(ptr as *const __m256i);
    let v1 = _mm256_loadu_si256(ptr.add(32) as *const __m256i);
    let vc = _mm256_set1_epi8(b',' as i8);
    let vn = _mm256_set1_epi8(b'\n' as i8);
    let vr = _mm256_set1_epi8(b'\r' as i8);
    let m0 = _mm256_or_si256(
        _mm256_cmpeq_epi8(v0, vc),
        _mm256_or_si256(_mm256_cmpeq_epi8(v0, vn), _mm256_cmpeq_epi8(v0, vr)),
    );
    let m1 = _mm256_or_si256(
        _mm256_cmpeq_epi8(v1, vc),
        _mm256_or_si256(_mm256_cmpeq_epi8(v1, vn), _mm256_cmpeq_epi8(v1, vr)),
    );
    let lo = _mm256_movemask_epi8(m0) as u32 as u64;
    let hi = _mm256_movemask_epi8(m1) as u32 as u64;
    lo | (hi << 32)
}

#[cfg(not(target_arch = "x86_64"))]
#[inline(always)]
unsafe fn mask64_delim(ptr: *const u8) -> u64 {
    let mut m = 0u64;
    for k in 0..64usize {
        let b = *ptr.add(k);
        if b == b',' || b == b'\n' || b == b'\r' {
            m |= 1u64 << k;
        }
    }
    m
}

#[inline(always)]
fn unescape_memchr(src: &[u8], out: &mut Vec<u8>) {
    out.clear();
    let mut p = 0usize;
    let n = src.len();
    while let Some(rel) = memchr(b'"', &src[p..]) {
        let hit = p + rel;
        out.extend_from_slice(&src[p..=hit]);
        p = if hit + 1 < n && src[hit + 1] == b'"' { hit + 2 } else { hit + 1 };
    }
    if p < n {
        out.extend_from_slice(&src[p..]);
    }
}

struct MaskCache {
    base: usize,
    bits: u64,
}

impl MaskCache {
    #[inline(always)]
    fn skip_to(&mut self, at: usize) {
        if self.bits != 0 {
            let rel = at.wrapping_sub(self.base);
            if rel < 64 {
                self.bits &= !0u64 << rel;
            } else {
                self.bits = 0;
            }
        }
    }

    #[inline(always)]
    unsafe fn next_delim(&mut self, data: &[u8], start: usize, cap_end: usize) -> usize {
        self.skip_to(start);
        if self.bits != 0 {
            let tz = self.bits.trailing_zeros() as usize;
            let hit = self.base + tz;
            if hit < cap_end {
                self.bits &= self.bits - 1;
                return hit;
            }
            return cap_end;
        }
        let n = data.len();
        let mut p = start;
        while p + 64 <= n && p < cap_end {
            let m = mask64_delim(data.as_ptr().add(p));
            if m != 0 {
                let tz = m.trailing_zeros() as usize;
                let hit = p + tz;
                self.base = p;
                self.bits = m & (m - 1);
                return hit.min(cap_end);
            }
            p += 64;
        }
        if p >= cap_end {
            return cap_end;
        }
        match memchr3(b',', b'\n', b'\r', data.get_unchecked(p..cap_end)) {
            Some(rel) => p + rel,
            None => cap_end,
        }
    }
}

fn parse_maxopt_avx2(data: &[u8], mode: Mode, opts: BenchOpts) -> Result<PassOut, String> {
    let n = data.len();
    let mut i = 0usize;
    let mut rows = 0u64;
    let mut fields = 0u64;
    let mut unesc = 0u64;
    let mut h = init_hash(mode);
    let mut scratch = Vec::with_capacity(4096);
    let mut mc = MaskCache { base: 0, bits: 0 };

    unsafe {
        while i < n {
            let mut nf = 0usize;
            loop {
                if nf >= opts.max_fields_per_row {
                    return Err(format!("too many fields at line {}", line_at(data, i)));
                }
                if i < n && *data.get_unchecked(i) == b'"' {
                    let cstart = i + 1;
                    let cap_end = (cstart.saturating_add(opts.max_field_bytes).saturating_add(1)).min(n);
                    let mut q = cstart;
                    let mut has_esc = false;
                    let close = loop {
                        match memchr(b'"', data.get_unchecked(q..cap_end)) {
                            None => {
                                if cap_end < n {
                                    return Err(format!("field too large at line {}", line_at(data, cstart)));
                                }
                                return Err(format!("unclosed quote at line {}", line_at(data, n)));
                            }
                            Some(rel) => {
                                let hit = q + rel;
                                if hit + 1 < n && *data.get_unchecked(hit + 1) == b'"' {
                                    has_esc = true;
                                    q = hit + 2;
                                    if q > cap_end {
                                        return Err(format!("field too large at line {}", line_at(data, cstart)));
                                    }
                                } else {
                                    break hit;
                                }
                            }
                        }
                    };
                    if close - cstart > opts.max_field_bytes {
                        return Err(format!("field too large at line {}", line_at(data, cstart)));
                    }
                    let f: &[u8] = if has_esc {
                        unescape_memchr(data.get_unchecked(cstart..close), &mut scratch);
                        &scratch
                    } else {
                        data.get_unchecked(cstart..close)
                    };
                    nf += 1;
                    unesc += f.len() as u64;
                    h = fold_field(mode, h, f);
                    i = close + 1;
                    if i >= n {
                        break;
                    }
                    let c = *data.get_unchecked(i);
                    if c == b',' {
                        i += 1;
                    } else if c == b'\n' {
                        i += 1;
                        break;
                    } else if c == b'\r' {
                        i += if i + 1 < n && *data.get_unchecked(i + 1) == b'\n' { 2 } else { 1 };
                        break;
                    } else {
                        return Err(format!("trailing after quote at line {}", line_at(data, i)));
                    }
                } else {
                    let start = i;
                    let cap_end = (start.saturating_add(opts.max_field_bytes).saturating_add(1)).min(n);
                    let stop = mc.next_delim(data, start, cap_end);
                    if stop - start > opts.max_field_bytes {
                        return Err(format!("field too large at line {}", line_at(data, start)));
                    }
                    if nf == 0 && stop == start && stop < n {
                        let c = *data.get_unchecked(stop);
                        if c == b'\n' || c == b'\r' {
                            i = stop + if c == b'\r' && stop + 1 < n && *data.get_unchecked(stop + 1) == b'\n' { 2 } else { 1 };
                            break;
                        }
                    }
                    let f = data.get_unchecked(start..stop);
                    nf += 1;
                    unesc += f.len() as u64;
                    h = fold_field(mode, h, f);
                    i = stop;
                    if i >= n {
                        break;
                    }
                    let c = *data.get_unchecked(i);
                    if c == b',' {
                        i += 1;
                    } else if c == b'\n' {
                        i += 1;
                        break;
                    } else {
                        i += if i + 1 < n && *data.get_unchecked(i + 1) == b'\n' { 2 } else { 1 };
                        break;
                    }
                }
            }
            rows += 1;
            fields += nf as u64;
            h = fold_row_end(mode, h, nf as u64);
        }
    }
    Ok(PassOut { rows, fields, unesc, hash: h, line: 0 })
}

fn main() {
    run_cli(parse_maxopt_avx2);
}
