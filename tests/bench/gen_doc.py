#!/usr/bin/env python3
"""Generate the deterministic JSON fixture both the A and C benchmarks parse.

The document is a JSON array of 20k records mixing ints, floats, strings,
bools, nested arrays and nested objects -- ~2 MB of text.
"""
import argparse
import json


def build(n_records=20000):
    recs = []
    xk = 12345
    for i in range(n_records):
        xk = (xk * 1103515245 + 12345) % 2147483648
        recs.append({
            "id": i,
            "name": "user_%d" % (i % 1000),
            "score": round((xk % 100000) / 1000.0, 6),
            "active": (i % 3) != 0,
            "tags": ["t%d" % (i % 7), "t%d" % (i % 11), "t%d" % (i % 13)],
            "nested": {"x": (xk % 977) / 7.0, "y": xk % 1000003},
        })
    return recs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="tests/bench/data/doc.json")
    ap.add_argument("--records", type=int, default=20000)
    a = ap.parse_args()
    text = json.dumps(build(a.records), separators=(",", ":"))
    with open(a.out, "w") as f:
        f.write(text)
    print("%s: %d bytes" % (a.out, len(text)))


if __name__ == "__main__":
    main()
