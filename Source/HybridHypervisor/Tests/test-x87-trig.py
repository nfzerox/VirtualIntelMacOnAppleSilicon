#!/usr/bin/env python3
"""Check the monitor's fixed-point fsin/fcos core against a 140-digit reference.

Compiles Tests/test-x87-trig.c for the host, feeds it random arguments across the
monitor's range (2^-32 <= |x| < 2^30), values next to multiples of pi/2 and the range
edges, and requires every accepted result within 2^-108 of the true value. Values the
core declines must be the near-multiple cases it is allowed to hand to TCG.
"""
from decimal import Decimal, getcontext
from pathlib import Path
import random
import subprocess
import sys
import tempfile

getcontext().prec = 140
HERE = Path(__file__).resolve().parent


def arctan_inv(n):
    x = Decimal(1) / n
    x2, term, total, k = x * x, x, Decimal(0), 0
    while term > Decimal(10) ** -138:
        total += term / (2 * k + 1) if k % 2 == 0 else -term / (2 * k + 1)
        term *= x2
        k += 1
    return total


PI = 16 * arctan_inv(5) - 4 * arctan_inv(239)


def sin_cos(x):
    k = int((x / (PI / 2)).to_integral_value())
    r = x - k * (PI / 2)
    s, c, term, n = Decimal(0), Decimal(0), Decimal(1), 0
    while abs(term) > Decimal(10) ** -138 or n < 4:
        if n % 4 == 0:
            c += term
        elif n % 4 == 1:
            s += term
        elif n % 4 == 2:
            c -= term
        else:
            s -= term
        n += 1
        term = term * r / n
    return [(s, c), (c, -s), (-s, -c), (-c, s)][k % 4]


def value(m, e):
    return Decimal(m) * Decimal(2) ** (e - 63)


def cases(rng):
    out = []
    for _ in range(4000):
        e = rng.randint(-32, 29)
        out.append((rng.getrandbits(63) | 1 << 63, e))
    for k in list(range(1, 200)) + [rng.randint(1, 1 << 29) for _ in range(300)]:
        x = k * PI / 2
        e = int(x.ln() / Decimal(2).ln())
        while Decimal(2) ** e > x:
            e -= 1
        m = int(x / Decimal(2) ** (e - 63))
        for d in (-3, -1, 0, 1, 2, 1 << 12, -(1 << 20)):
            mm = m + d
            if mm >> 63 == 1 and mm < 1 << 64 and -32 <= e <= 29:
                out.append((mm, e))
    out += [(1 << 63, -32), ((1 << 64) - 1, 29), (1 << 63, 29), ((1 << 64) - 1, -33), (1 << 63, 30)]
    return out


def main():
    rng = random.Random(20261118)
    with tempfile.TemporaryDirectory() as scratch:
        exe = Path(scratch) / "trig"
        subprocess.run(["xcrun", "clang", "-O2", "-Wall", "-Wextra", "-Werror", str(HERE / "test-x87-trig.c"), "-o", str(exe)], check=True)
        inputs = [(m, e, w) for m, e in cases(rng) for w in (0, 1)]
        text = "".join(f"{m:x} {e} {w}\n" for m, e, w in inputs)
        lines = subprocess.run([str(exe)], input=text, capture_output=True, text=True, check=True).stdout.splitlines()
    assert len(lines) == len(inputs)
    worst, accepted, declined = Decimal(0), 0, 0
    limit = Decimal(2) ** -108
    for (m, e, w), line in zip(inputs, lines):
        x = value(m, e)
        if not -32 <= e <= 29:
            assert line == "fallback", (m, e, line)
            continue
        if line == "fallback":
            # Allowed only within 2^-50 of a multiple of pi/2.
            q = x / (PI / 2)
            assert abs(q - q.to_integral_value()) < Decimal(2) ** -49, (hex(m), e, w)
            declined += 1
            continue
        _, neg, hi, lo = line.split()
        got = Decimal(int(hi + lo, 16)) / Decimal(2) ** 127
        if neg == "1":
            got = -got
        want = sin_cos(x)[w]
        err = abs(got - want)
        worst = max(worst, err)
        assert err < limit, (hex(m), e, w, str(got), str(want), float(err))
        accepted += 1
    print(f"x87 trig: {accepted} checked, {declined} near multiples of pi/2 left to TCG, worst error 2^{float(worst.ln() / Decimal(2).ln()) if worst else -999:.1f}")


if __name__ == "__main__":
    sys.exit(main())
