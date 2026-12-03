fn main() {
    let n: usize = 5_000_000;
    let mut sieve = vec![true; n + 1];
    sieve[0] = false; sieve[1] = false;
    let mut p = 2usize;
    while p * p <= n {
        if sieve[p] {
            let mut q = p * p;
            while q <= n { sieve[q] = false; q += p; }
        }
        p += 1;
    }
    println!("{}", sieve.iter().filter(|&&x| x).count());
}
