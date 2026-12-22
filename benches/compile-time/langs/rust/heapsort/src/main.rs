fn sift_down(a: &mut [u64], start: usize, end: usize) {
    let mut root = start;
    while root * 2 + 1 <= end {
        let child = root * 2 + 1;
        let mut sw = root;
        if a[sw] < a[child] { sw = child; }
        if child + 1 <= end && a[sw] < a[child + 1] { sw = child + 1; }
        if sw == root { return; }
        a.swap(root, sw);
        root = sw;
    }
}
fn main() {
    let n: usize = 500_000;
    let mut a = vec![0u64; n];
    let mut s: u64 = 0x9e3779b97f4a7c15u64;
    for i in 0..n {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        a[i] = s;
    }
    let mut i = n / 2;
    while i > 0 { sift_down(&mut a, i - 1, n - 1); i -= 1; }
    let mut end = n - 1;
    while end > 0 { a.swap(end, 0); sift_down(&mut a, 0, end - 1); end -= 1; }
    let mut h: u64 = 14695981039346656037u64;
    for v in a { h ^= v; h = h.wrapping_mul(1099511628211u64); }
    println!("{}", h);
}