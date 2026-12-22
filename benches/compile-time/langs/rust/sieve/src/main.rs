fn main() {
    let n: usize = 10_000_000;
    let mut is_comp = vec![0u8; n + 1];
    let mut i: usize = 2;
    while i * i <= n {
        if is_comp[i] == 0 {
            let mut j = i * i;
            while j <= n {
                is_comp[j] = 1;
                j += i;
            }
        }
        i += 1;
    }
    let mut count: u64 = 0;
    let mut sum: u64 = 0;
    for k in 2..=n {
        if is_comp[k] == 0 {
            count += 1;
            sum += k as u64;
        }
    }
    println!("{} {}", count, sum);
}