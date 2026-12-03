N = 5000000
sieve = bytearray(b"\x01") * (N + 1)
sieve[0] = sieve[1] = 0
p = 2
while p * p <= N:
    if sieve[p]:
        sieve[p*p::p] = b"\x00" * (((N - p*p)//p) + 1)
    p += 1
print(sum(sieve))
