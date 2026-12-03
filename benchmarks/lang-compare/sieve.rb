N = 5_000_000
sieve = Array.new(N + 1, true)
sieve[0] = sieve[1] = false
p = 2
while p * p <= N
  if sieve[p]
    q = p * p
    while q <= N
      sieve[q] = false
      q += p
    end
  end
  p += 1
end
puts sieve.count(true)
