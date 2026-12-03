N = 50000000
M = 1000000007
s = 0
for i in range(N):
    s = (s * 3 + i) % M
print(s)
