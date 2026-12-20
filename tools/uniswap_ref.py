#!/usr/bin/env python3
"""Independent reference implementation of the Uniswap v3 core math in Python.

Python integers are arbitrary precision, so this port is a straightforward
transcription of the Solidity libraries with no limb arithmetic to get wrong.
It is used to generate golden test vectors for the C++ implementation:

    python3 tools/uniswap_ref.py --out tests/data --seed 7

and to sanity-check the TickMath magic constants against a 100-digit decimal
evaluation of sqrt(1.0001)^tick.
"""
from __future__ import annotations

import argparse
import random
from decimal import Decimal, getcontext
from pathlib import Path

MAX_U256 = (1 << 256) - 1
MAX_U160 = (1 << 160) - 1
Q96 = 1 << 96
MIN_TICK, MAX_TICK = -887272, 887272
MIN_SQRT_RATIO = 4295128739
MAX_SQRT_RATIO = 1461446703485210103287273052203988822378723970342

TICK_FACTORS = [
    0xFFFCB933BD6FAD37AA2D162D1A594001, 0xFFF97272373D413259A46990580E213A,
    0xFFF2E50F5F656932EF12357CF3C7FDCC, 0xFFE5CACA7E10E4E61C3624EAA0941CD0,
    0xFFCB9843D60F6159C9DB58835C926644, 0xFF973B41FA98C081472E6896DFB254C0,
    0xFF2EA16466C96A3843EC78B326B52861, 0xFE5DEE046A99A2A811C461F1969C3053,
    0xFCBE86C7900A88AEDCFFC83B479AA3A4, 0xF987A7253AC413176F2B074CF7815E54,
    0xF3392B0822B70005940C7A398E4B70F3, 0xE7159475A2C29B7443B29C7FA6E889D9,
    0xD097F3BDFD2022B8845AD8F792AA5825, 0xA9F746462D870FDF8A65DC1F90E061E5,
    0x70D869A156D2A1B890BB3DF62BAF32F7, 0x31BE135F97D08FD981231505542FCFA6,
    0x9AA508B5B7A84E1C677DE54F3E99BC9, 0x5D6AF8DEDB81196699C329225EE604,
    0x2216E584F5FA1EA926041BEDFE98, 0x48A170391F7DC42444E8FA2,
]


class Revert(Exception):
    pass


def mul_div(a: int, b: int, d: int) -> int:
    if d == 0:
        raise Revert("zero denominator")
    r = a * b // d
    if r > MAX_U256:
        raise Revert("overflow")
    return r


def mul_div_up(a: int, b: int, d: int) -> int:
    if d == 0:
        raise Revert("zero denominator")
    q, rem = divmod(a * b, d)
    if rem:
        q += 1
    if q > MAX_U256:
        raise Revert("overflow")
    return q


def div_up(a: int, d: int) -> int:
    q, r = divmod(a, d)
    return q + (1 if r else 0)


def sqrt_ratio_at_tick(tick: int) -> int:
    abs_tick = abs(tick)
    if abs_tick > MAX_TICK:
        raise Revert("T")
    ratio = TICK_FACTORS[0] if abs_tick & 1 else 1 << 128
    for i in range(1, 20):
        if abs_tick & (1 << i):
            ratio = (ratio * TICK_FACTORS[i]) >> 128
    if tick > 0:
        ratio = MAX_U256 // ratio
    return (ratio >> 32) + (0 if ratio % (1 << 32) == 0 else 1)


def tick_at_sqrt_ratio(sqrt_p: int) -> int:
    if not (MIN_SQRT_RATIO <= sqrt_p < MAX_SQRT_RATIO):
        raise Revert("R")
    lo, hi = MIN_TICK, MAX_TICK
    while lo < hi:  # greatest tick with ratio(tick) <= sqrt_p
        mid = (lo + hi + 1) // 2
        if sqrt_ratio_at_tick(mid) <= sqrt_p:
            lo = mid
        else:
            hi = mid - 1
    return lo


def next_from_amount0_up(sp: int, liq: int, amount: int, add: bool) -> int:
    if amount == 0:
        return sp
    num1 = liq << 96
    product = amount * sp
    if add:
        if product <= MAX_U256:
            denom = num1 + product
            if denom <= MAX_U256:
                return mul_div_up(num1, sp, denom)
        return div_up(num1, num1 // sp + amount)
    if product > MAX_U256 or not num1 > product:
        raise Revert("underflow")
    r = mul_div_up(num1, sp, num1 - product)
    if r > MAX_U160:
        raise Revert("u160")
    return r


def next_from_amount1_down(sp: int, liq: int, amount: int, add: bool) -> int:
    if add:
        q = (amount << 96) // liq if amount <= MAX_U160 else mul_div(amount, Q96, liq)
        r = sp + q
        if r > MAX_U160:
            raise Revert("u160")
        return r
    q = div_up(amount << 96, liq) if amount <= MAX_U160 else mul_div_up(amount, Q96, liq)
    if not sp > q:
        raise Revert("underflow")
    return sp - q


def next_from_input(sp, liq, amt, z4o):
    return next_from_amount0_up(sp, liq, amt, True) if z4o else next_from_amount1_down(sp, liq, amt, True)


def next_from_output(sp, liq, amt, z4o):
    return next_from_amount1_down(sp, liq, amt, False) if z4o else next_from_amount0_up(sp, liq, amt, False)


def amount0_delta(a: int, b: int, liq: int, up: bool) -> int:
    if a > b:
        a, b = b, a
    n1, n2 = liq << 96, b - a
    return div_up(mul_div_up(n1, n2, b), a) if up else mul_div(n1, n2, b) // a


def amount1_delta(a: int, b: int, liq: int, up: bool) -> int:
    if a > b:
        a, b = b, a
    return mul_div_up(liq, b - a, Q96) if up else mul_div(liq, b - a, Q96)


def swap_step(cur: int, target: int, liq: int, remaining: int, fee: int):
    """remaining > 0 => exact input, < 0 => exact output (Solidity int256 semantics)."""
    z4o = cur >= target
    exact_in = remaining >= 0
    amount_in = amount_out = 0
    if exact_in:
        less_fee = mul_div(remaining, 10**6 - fee, 10**6)
        amount_in = amount0_delta(target, cur, liq, True) if z4o else amount1_delta(cur, target, liq, True)
        nxt = target if less_fee >= amount_in else next_from_input(cur, liq, less_fee, z4o)
    else:
        amount_out = amount1_delta(target, cur, liq, False) if z4o else amount0_delta(cur, target, liq, False)
        nxt = target if -remaining >= amount_out else next_from_output(cur, liq, -remaining, z4o)
    mx = target == nxt
    if z4o:
        if not (mx and exact_in):
            amount_in = amount0_delta(nxt, cur, liq, True)
        if not (mx and not exact_in):
            amount_out = amount1_delta(nxt, cur, liq, False)
    else:
        if not (mx and exact_in):
            amount_in = amount1_delta(cur, nxt, liq, True)
        if not (mx and not exact_in):
            amount_out = amount0_delta(cur, nxt, liq, False)
    if not exact_in and amount_out > -remaining:
        amount_out = -remaining
    if exact_in and nxt != target:
        fee_amount = remaining - amount_in
    else:
        fee_amount = mul_div_up(amount_in, fee, 10**6 - fee)
    return nxt, amount_in, amount_out, fee_amount


def check_tick_constants() -> tuple[float, float]:
    """Relative error of sqrt_ratio_at_tick vs a 100-digit decimal evaluation.

    Returns (worst error over single-bit negative ticks, worst error over a broad tick set).
    A negative tick -2^i evaluates exactly one constant, so the first number isolates each
    constant; the second is dominated by the inherent truncation of the Q128.128
    intermediate at extreme ticks (~2^-64).
    """
    getcontext().prec = 100
    base = Decimal("1.0001").sqrt()

    def rel_err(t: int) -> Decimal:
        exact = base**t * Q96
        got = Decimal(sqrt_ratio_at_tick(t))
        # Allow the 1 unit of round-up from the Q128.128 -> Q64.96 downcast.
        return max(abs(got - exact) - 1, Decimal(0)) / exact

    single = max(rel_err(-(1 << i)) for i in range(20))
    broad_ticks = [MIN_TICK, MAX_TICK] + [s * ((1 << i) | 1) for i in range(1, 20) for s in (1, -1)]
    broad = max(rel_err(t) for t in broad_ticks)
    return float(single), float(broad)


def rand_u(rng: random.Random, max_bits: int) -> int:
    bits = rng.randint(1, max_bits)
    return rng.getrandbits(bits) | (1 << (bits - 1))


def generate(out: Path, seed: int) -> None:
    rng = random.Random(seed)
    out.mkdir(parents=True, exist_ok=True)

    with open(out / "mul_div.txt", "w") as f:
        n = 0
        while n < 3000:
            a, b, d = rand_u(rng, 256), rand_u(rng, 256), rand_u(rng, 256)
            try:
                f.write(f"{a:x} {b:x} {d:x} {mul_div(a, b, d):x} {mul_div_up(a, b, d):x}\n")
                n += 1
            except Revert:
                pass

    with open(out / "tick_math.txt", "w") as f:
        ticks = list(range(-300, 301)) + [MIN_TICK, MAX_TICK, MIN_TICK + 1, MAX_TICK - 1]
        ticks += [rng.randint(MIN_TICK, MAX_TICK) for _ in range(2000)]
        for t in ticks:
            f.write(f"{t} {sqrt_ratio_at_tick(t):x}\n")
        for _ in range(500):  # inverse: random prices
            p = rng.randint(MIN_SQRT_RATIO, MAX_SQRT_RATIO - 1)
            f.write(f"P {p:x} {tick_at_sqrt_ratio(p)}\n")

    with open(out / "swap_step.txt", "w") as f:
        n = 0
        while n < 4000:
            t0 = rng.randint(-200000, 200000)
            cur = sqrt_ratio_at_tick(t0)
            # target a few hundred ticks away, either direction, sometimes not on a tick
            tgt = sqrt_ratio_at_tick(max(MIN_TICK, min(MAX_TICK, t0 + rng.randint(-5000, 5000))))
            if rng.random() < 0.3:
                tgt += rng.randint(0, 1 << 40)
            liq = rand_u(rng, 120)
            rem = rand_u(rng, rng.choice([40, 80, 120, 140]))
            if rng.random() < 0.5:
                rem = -rem
            fee = rng.choice([100, 500, 3000, 10000, 0, 999999 // 2])
            if cur == tgt:
                continue
            try:
                r = swap_step(cur, tgt, liq, rem, fee)
            except Revert:
                continue
            f.write(f"{cur:x} {tgt:x} {liq:x} {'-' if rem < 0 else '+'}{abs(rem):x} {fee} "
                    f"{r[0]:x} {r[1]:x} {r[2]:x} {r[3]:x}\n")
            n += 1

    with open(out / "deltas.txt", "w") as f:
        n = 0
        while n < 3000:
            a = sqrt_ratio_at_tick(rng.randint(-400000, 400000))
            b = sqrt_ratio_at_tick(rng.randint(-400000, 400000))
            liq = rand_u(rng, 128)
            if a == b:
                continue
            try:
                f.write(f"{a:x} {b:x} {liq:x} {amount0_delta(a, b, liq, False):x} "
                        f"{amount0_delta(a, b, liq, True):x} {amount1_delta(a, b, liq, False):x} "
                        f"{amount1_delta(a, b, liq, True):x}\n")
                n += 1
            except Revert:
                pass


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", type=Path, default=Path("tests/data"))
    ap.add_argument("--seed", type=int, default=7)
    args = ap.parse_args()

    assert sqrt_ratio_at_tick(MIN_TICK) == MIN_SQRT_RATIO
    assert sqrt_ratio_at_tick(MAX_TICK) == MAX_SQRT_RATIO
    assert sqrt_ratio_at_tick(0) == Q96
    single, broad = check_tick_constants()
    print(f"TickMath relative error vs 100-digit decimal: per-constant {single:.3e}, "
          f"all ticks {broad:.3e}")
    assert single < 1e-25, "a TickMath constant is wrong"
    assert broad < 1e-18, "TickMath error larger than Q128.128 truncation allows"
    generate(args.out, args.seed)
    print(f"wrote vectors to {args.out}")


if __name__ == "__main__":
    main()
