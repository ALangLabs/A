fn main() {
    let n: u64 = 50_000_000;
    let m: u64 = 1_000_000_007;
    let mut s: u64 = 0;
    for i in 0..n {
        s = (s * 3 + i) % m;
    }
    println!("{}", s);
}
