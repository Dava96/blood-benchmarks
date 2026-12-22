fn main() {
    let size: i32 = 2000;
    let inv: f64 = 2.0 / (size as f64);
    let mut h: u64 = 14695981039346656037u64;
    let mut inside: u64 = 0;
    for y in 0..size {
        let ci = (y as f64) * inv - 1.0;
        for x in 0..size {
            let cr = (x as f64) * inv - 1.5;
            let mut zr = 0.0f64;
            let mut zi = 0.0f64;
            let mut ok: u64 = 1;
            for _ in 0..50 {
                let tr = zr * zr - zi * zi + cr;
                let ti = 2.0 * zr * zi + ci;
                zr = tr;
                zi = ti;
                if zr * zr + zi * zi > 4.0 {
                    ok = 0;
                    break;
                }
            }
            inside += ok;
            h ^= ok;
            h = h.wrapping_mul(1099511628211u64);
        }
    }
    println!("{} {}", inside, h);
}