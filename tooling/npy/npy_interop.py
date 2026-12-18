#!/usr/bin/env python3
"""NumPy interop harness for A's `.npy`/`.npz` support (stdlib/std/math/npy.astra,
npz.astra).

Two jobs:

  gen     (re)write the committed reference fixtures under
          tests/integration/cases/stdlib/npy_data/ with NumPy itself, so the
          golden suite reads files NumPy wrote without needing NumPy on CI.

  check   run an A program that writes `.npy`/`.npz` files, then open every one
          of them with NumPy and compare dtype/shape/values against this
          script's CASES table. This is the "NumPy can open what A writes"
          evidence; it needs NumPy, so it is not part of ctest.

Usage:
    python3 tooling/npy/npy_interop.py gen
    python3 tooling/npy/npy_interop.py check build/a [outdir]
"""

import os
import subprocess
import sys
import tempfile

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIXTURES = os.path.join(ROOT, "tests", "integration", "cases", "stdlib", "npy_data")

# name -> (dtype, values, shape).  Values are chosen so that every element is
# exactly representable both in the dtype and in A's f64 array storage.
CASES = {
    "f4_2x3": ("<f4", [1.5, -2.25, 0.5, 8.0, 1024.0, -0.125], (2, 3)),
    "f8_vec": ("<f8", [1.5, -2.25, 1e300, -3.141592653589793, 0.0], (5,)),
    "f2_vec": ("<f2", [1.5, -0.25, 65504.0, 6.103515625e-05], (4,)),
    "i1_vec": ("|i1", [-128, 127, 0, -1], (4,)),
    "i2_vec": ("<i2", [-32768, 32767, 0, -1], (4,)),
    "i4_2x2": ("<i4", [-2147483648, 2147483647, 0, -1], (2, 2)),
    "i8_vec": ("<i8", [-1, 0, 1, 4096, -1234567890123], (5,)),
    "u1_bytes": ("|u1", [0, 1, 127, 128, 255], (5,)),
    "u2_vec": ("<u2", [0, 65535, 300], (3,)),
    "u4_vec": ("<u4", [0, 4294967295, 7], (3,)),
    "empty": ("<f8", [], (0,)),
    "scalar0d": ("<f8", [42.5], ()),
    "arr3d": ("<f4", [float(i) for i in range(8)], (2, 2, 2)),
    "special_f8": ("<f8", [float("inf"), float("-inf"), float("nan"), -0.0, 5e-324], (5,)),
}


def write_fixtures():
    os.makedirs(FIXTURES, exist_ok=True)
    for name, (dtype, values, shape) in CASES.items():
        arr = np.array(values, dtype=dtype).reshape(shape)
        np.save(os.path.join(FIXTURES, name + ".npy"), arr)
    # Reject-me fixtures: NumPy itself writes these, and A must refuse them
    # with a clear error rather than misread the payload.
    fortran = np.asfortranarray(np.array([[1.0, 2.0, 3.0], [4.0, 5.0, 6.0]], dtype="<f8"))
    np.save(os.path.join(FIXTURES, "bad_fortran.npy"), fortran)
    np.save(os.path.join(FIXTURES, "bad_bigendian.npy"), np.array([1.5, 2.5], dtype=">f8"))
    full = np.array([[1.5, 2.5, 3.5], [4.5, 5.5, 6.5]], dtype="<f8")
    np.save(os.path.join(FIXTURES, "bad_truncated.npy"), full)
    with open(os.path.join(FIXTURES, "bad_truncated.npy"), "r+b") as f:
        f.truncate(f.seek(0, os.SEEK_END) - 20)
    np.save(os.path.join(FIXTURES, "bad_oversize.npy"), full)
    # Header says (2, 3) f8 -> 48 payload bytes, file carries 5 elements (40).
    with open(os.path.join(FIXTURES, "bad_oversize.npy"), "r+b") as f:
        data = f.read()
        f.seek(0)
        f.write(data[:-8])
        f.truncate()
    with open(os.path.join(FIXTURES, "bad_magic.npy"), "wb") as f:
        f.write(b"not a numpy file at all\n")
    # Header cut short: the length field promises more header bytes than exist.
    np.save(os.path.join(FIXTURES, "bad_header_trunc.npy"), full)
    with open(os.path.join(FIXTURES, "bad_header_trunc.npy"), "r+b") as f:
        f.truncate(40)
    # An unsupported but legal dtype (u64 values above 2^63 do not fit f64).
    np.save(os.path.join(FIXTURES, "bad_u8.npy"), np.array([1, 2], dtype="<u8"))
    # npz: one stored (savez) and one deflated (savez_compressed) archive.
    np.savez(os.path.join(FIXTURES, "pair_stored.npz"),
             w=np.array([[1.0, 2.0], [3.0, 4.0]], dtype="<f4"),
             b=np.array([0.5, -0.5], dtype="<f8"))
    np.savez_compressed(os.path.join(FIXTURES, "pair_deflate.npz"),
                        w=np.arange(24, dtype="<f8").reshape(2, 3, 4),
                        b=np.array([10, 20, 30], dtype="<i4"))
    print("wrote %d .npy fixtures and 2 .npz archives to %s" % (len(CASES) + 5, FIXTURES))


def check(a_bin, outdir):
    for name, (dtype, values, shape) in CASES.items():
        path = os.path.join(outdir, name + ".npy")
        if not os.path.exists(path):
            raise SystemExit("FAIL %s: A did not write %s" % (name, path))
        got = np.load(path)
        want = np.array(values, dtype=dtype).reshape(shape)
        if got.dtype.newbyteorder("<") != want.dtype.newbyteorder("<"):
            raise SystemExit("FAIL %s: dtype %s, want %s" % (name, got.dtype, want.dtype))
        if got.shape != want.shape:
            raise SystemExit("FAIL %s: shape %s, want %s" % (name, got.shape, want.shape))
        if not np.array_equal(got, want, equal_nan=True):
            raise SystemExit("FAIL %s: values %r, want %r" % (name, got, want))
        print("ok   %-12s dtype=%-4s shape=%s" % (name, got.dtype, got.shape))
    # npz read back by NumPy: stored members and the 3-D / int members.
    z = np.load(os.path.join(outdir, "pair_out.npz"))
    if sorted(z.files) != ["b", "w"]:
        raise SystemExit("FAIL npz: members %r" % (z.files,))
    if not np.array_equal(z["w"], np.arange(24, dtype="<f8").reshape(2, 3, 4)):
        raise SystemExit("FAIL npz: member 'w' mismatch")
    if not np.array_equal(z["b"], np.array([10, 20, 30], dtype="<f8")):
        raise SystemExit("FAIL npz: member 'b' mismatch")
    print("ok   pair_out.npz members=%r" % (z.files,))
    print("ALL INTEROP CHECKS PASSED (%d npy + 1 npz opened by numpy %s)"
          % (len(CASES), np.__version__))


def main(argv):
    if len(argv) >= 2 and argv[1] == "gen":
        write_fixtures()
        return 0
    if len(argv) >= 3 and argv[1] == "check":
        a_bin = argv[2]
        outdir = argv[3] if len(argv) > 3 else tempfile.mkdtemp(prefix="a_npy_out_")
        os.makedirs(outdir, exist_ok=True)
        script = os.path.join(ROOT, "tooling", "npy", "interop_write.astra")
        env = dict(os.environ)
        env["A_NPY_OUT"] = outdir
        subprocess.run([a_bin, "run", script], check=True, env=env)
        check(a_bin, outdir)
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
