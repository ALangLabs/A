N = 20000000
acc = 0.5
for i in range(N):
    acc = acc * 1.0000001 + 0.25
    if acc > 1e12:
        acc = acc - 1e12
print(acc)
