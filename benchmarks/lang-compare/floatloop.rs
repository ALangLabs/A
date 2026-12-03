fn main() {
    let n: u64 = 20_000_000;
    let mut acc: f64 = 0.5;
    for i in 0..n {
        acc = acc * 1.0000001 + 0.25;
        if acc > 1e12 { acc -= 1e12; }
        let _ = i;
    }
    println!("{}", acc);
}
