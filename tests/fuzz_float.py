"""float programs for fuzz.py --float: expressions over three floats a thread loads, of the operations whose result
the Direct3D 11.3 functional specification fixes, compiled with IEEE strictness (D3DCOMPILE_IEEE_STRICTNESS: no
REFACTORING_ALLOWED flag, so "everything is precise", Microsoft Learn's precise modifier page, and no driver may fuse a
multiply into an add or reorder). each expression's reference is the set of words the specification allows:

- add, sub and mul are correctly rounded (3.1.3.1), on inputs whose denormals are flushed to a signed zero, with a
  denormal result flushed as well (3.1.3.2); where an exact result is under the smallest normal the specification does
  not say whether it is rounded before the flush, so the smallest normal and the zero are both allowed. a zero sum of
  two nonzero values may have either sign (22.10.1's table: "+-F or +-0").
- min and max return the operand that is not NaN, compare flushed values, and may return the chosen one flushed or not;
  two zeros may compare either way (3.1.3.2, 22.10.10, 22.10.11). saturate is min(1, max(0, x)) with NaN to 0 (22.19.1).
- floor, ceil, round (to nearest even) and trunc are exact (22.10.14 to 22.10.17); comparisons ignore a zero's sign and
  are false with a NaN (3.1.3.1); a select moves its operand unchanged, denormal or not (3.1.3.2).
- ftoi and ftou round toward zero, clamp, and give 0 for NaN (22.13.3, 22.13.4); itof and utof "strongly recommend"
  rounding to nearest even (22.13.5, 22.13.6), so both neighbours of an inexact integer are allowed.
- a NaN result may be any NaN (3.1.3.2).
"""
import itertools
import random

import numpy as np

THREADS = 64
NAN = -1  # stands for every NaN in a set of allowed words
LIMIT = 64  # allowed words an expression may have before it is left unjudged
SIGN = 0x80000000
MIN_NORMAL = 0x00800000

INTERESTING = [0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x007FFFFF, 0x807FFFFF, MIN_NORMAL, 0x80800000,
               0x3F800000, 0xBF800000, 0x3F000000, 0xBF000000, 0x3FC00000, 0xC0200000, 0x4B000000, 0xCB000000,
               0x4AFFFFFF, 0x4B800000, 0x4F000000, 0xCF000000, 0x4F800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000,
               0xFF800000, 0x7FC00000, 0x3DCCCCCD, 0x3EAAAAAB, 0x34000000, 0x33800000]
# literals: finite, not denormal (a compiler may flush a denormal literal)
LITERALS = [w for w in INTERESTING if (w & 0x7F800000) not in (0, 0x7F800000)] + [0, SIGN]


def value(word):
    return np.array([word], np.uint32).view(np.float32)[0]


def word(x):
    return int(np.array([x], np.float32).view(np.uint32)[0])


def is_nan(w):
    return w != NAN and (w & 0x7FFFFFFF) > 0x7F800000


def denormal(w):
    return (w & 0x7F800000) == 0 and (w & 0x7FFFFF) != 0


def flush(w):
    return w & SIGN if denormal(w) else w


def result(w):
    """the words an arithmetic result may be written as: NaN as any NaN, a denormal flushed, and near the smallest
    normal either side of the flush"""
    if is_nan(w):
        return {NAN}
    if denormal(w) or (w & 0x7FFFFFFF) == MIN_NORMAL:
        return {w & SIGN, (w & SIGN) | MIN_NORMAL}
    return {w}


class Unjudged(Exception):
    """more allowed words than LIMIT: the expression is not judged"""


def each(sets, compute):
    """the allowed words of an operation over every combination of its operands' allowed words"""
    out = set()
    for words in itertools.product(*sets):
        out |= compute(*words)
        if len(out) > LIMIT:
            raise Unjudged
    return out


def nan(w):
    return w == NAN or is_nan(w)


def arithmetic(op):
    def compute(x, y):
        if nan(x) or nan(y):
            return {NAN}
        fx, fy = value(flush(x)), value(flush(y))
        with np.errstate(all="ignore"):
            r = word(op(fx, fy))
        allowed = result(r)
        # a zero from two values not both zero: either sign
        if (r & 0x7FFFFFFF) == 0 and op is not np.multiply and (flush(x) | flush(y)) & 0x7FFFFFFF:
            allowed |= {0, SIGN}
        # a settled shared deviation, not the specification: Metal's compiler folds x * 1, x * -1, x + 0, x - 0 and 0 - x to x
        # (negated), which keeps a denormal x the operation would flush (both Mullion and D3DMetal, 2026-11-30)
        for keep, other in ((x, y), (y, x)):
            if op is np.multiply and other in (0x3F800000, 0xBF800000):
                allowed.add(keep ^ (other & SIGN))
            if op is not np.multiply and other & 0x7FFFFFFF == 0:
                allowed.add(keep if op is np.add or keep is x else keep ^ SIGN)
        return allowed
    return compute


def less(x, y):
    """x < y on flushed values, false with a NaN"""
    if nan(x) or nan(y):
        return False
    return value(flush(x)) < value(flush(y))


def choose(smaller):
    def compute(x, y):
        if nan(x) and nan(y):
            return {NAN}
        if nan(x) or nan(y):
            other = y if nan(x) else x
            return {other, flush(other)}
        fx, fy = value(flush(x)), value(flush(y))
        if fx == fy:  # equal after the flush, zeros of either sign among them: either operand
            picks = {x, y}
        else:
            picks = {x if (fx < fy) == smaller else y}
        return set().union(*({p, flush(p)} for p in picks))
    return compute


def saturate(x):
    """min(1, max(0, x)), each with the constant first (22.19.1): dest = 0 >= x ? 0 : x, then 1 < low ? 1 : low"""
    if nan(x):
        return {0}
    low = {0} if 0 >= value(flush(x)) else {x, flush(x)}
    return set().union(*({0x3F800000} if 1 < value(flush(w)) else {w, flush(w)} for w in low))


def rounding(op):
    def compute(x):
        if nan(x):
            return {NAN}
        return {word(op(value(flush(x))))}
    return compute


def to_int(x, signed):
    if nan(x):
        return 0
    v = float(value(flush(x)))
    low, high = (-2147483648, 2147483647) if signed else (0, 4294967295)
    return int(min(max(v, low), high)) & 0xFFFFFFFF


def from_int(n, signed):
    """the floats an integer may convert to: itself when exact, else its two neighbours"""
    if signed and n & SIGN:
        n -= 1 << 32
    near = word(np.float32(n))
    if int(value(near)) == n:
        return {near}
    other = word(np.nextafter(np.float32(n), np.float32(np.inf if float(value(near)) < n else -np.inf)))
    return {near, other}


def int_round_trip(signed):
    def compute(x):
        return from_int(to_int(x, signed), signed)
    return compute


def negate(x):
    if nan(x):
        return {NAN}
    return {x ^ SIGN, flush(x ^ SIGN)}


def absolute(x):
    """fxc writes abs(x) as max(-x, x): two zeros, or two denormals flushed to zeros, may come out either way"""
    if nan(x):
        return {NAN}
    return choose(False)(x ^ SIGN, x)


BINARY = {
    "add": (lambda a, b: f"({a} + {b})", arithmetic(np.add)),
    "sub": (lambda a, b: f"({a} - {b})", arithmetic(np.subtract)),
    "mul": (lambda a, b: f"({a} * {b})", arithmetic(np.multiply)),
    "min": (lambda a, b: f"min({a}, {b})", choose(True)),
    "max": (lambda a, b: f"max({a}, {b})", choose(False)),
}
UNARY = {
    "neg": (lambda a: f"(-{a})", negate),
    "abs": (lambda a: f"abs({a})", absolute),
    "floor": (lambda a: f"floor({a})", rounding(np.floor)),
    "ceil": (lambda a: f"ceil({a})", rounding(np.ceil)),
    "round": (lambda a: f"round({a})", rounding(np.rint)),
    "trunc": (lambda a: f"trunc({a})", rounding(np.trunc)),
    "saturate": (lambda a: f"saturate({a})", saturate),
    "int": (lambda a: f"float(int({a}))", int_round_trip(True)),
    "uint": (lambda a: f"float(uint({a}))", int_round_trip(False)),
}


def expression(rng, depth):
    """(its HLSL over a, b, c, its allowed words from a thread's inputs, whether it reads an input): every operation
    reads an input, so the GPU computes each"""
    def variable():
        name = rng.choice("abc")
        return name, (lambda env, name=name: {env[name]}), True

    if depth == 0 or rng.random() < 0.2:
        if rng.random() < 0.75:
            return variable()
        w = rng.choice(LITERALS)
        return f"asfloat(0x{w:08x}u)", (lambda env, w=w: {w}), False
    kind = rng.random()
    if kind < 0.3:
        op = rng.choice(list(UNARY))
        text, compute, reads = expression(rng, depth - 1)
        if not reads:
            text, compute, reads = variable()
        write, rule = UNARY[op]
        return write(text), (lambda env: each([compute(env)], rule)), True
    if kind < 0.4:
        parts = [expression(rng, depth - 1) for _ in range(4)]
        if not (parts[0][2] or parts[1][2]):
            parts[0] = variable()
        (c_text, c, _), (d_text, d, _), (x_text, x, _), (y_text, y, _) = parts

        def select(env):
            truths = {less(p, q) for p in c(env) for q in d(env)}
            out = set().union(*((x(env) if t else y(env)) for t in truths))
            if len(out) > LIMIT:
                raise Unjudged
            return out
        return f"(({c_text} < {d_text}) ? {x_text} : {y_text})", select, True
    op = rng.choice(list(BINARY))
    a_text, a, a_reads = expression(rng, depth - 1)
    b_text, b, b_reads = expression(rng, depth - 1)
    if not (a_reads or b_reads):
        a_text, a, a_reads = variable()
    write, rule = BINARY[op]
    return write(a_text, b_text), (lambda env: each([a(env), b(env)], rule)), True


# how a float result becomes a word: as it is, or through ftoi or ftou
OUTPUTS = {"bits": (lambda t: f"asuint({t})", lambda w: {w}),
           "ftoi": (lambda t: f"uint(int({t}))", lambda w: {to_int(w, True)}),
           "ftou": (lambda t: f"uint({t})", lambda w: {to_int(w, False)})}


def program(seed, count):
    rng = random.Random(seed)
    expressions = []
    for _ in range(count):
        text, compute, _ = expression(rng, rng.randint(2, 4))
        out = rng.choice(["bits", "bits", "ftoi", "ftou"])
        write, convert = OUTPUTS[out]
        expressions.append((write(text), compute, convert))
    inputs = [rng.choice(INTERESTING) if rng.random() < 0.6 else rng.getrandbits(32) for _ in range(THREADS * 3)]
    inputs += [0, 1]
    expected = []
    for thread in range(THREADS):
        env = dict(zip("abc", inputs[thread * 3:thread * 3 + 3]))
        for _, compute, convert in expressions:
            try:
                expected.append(set().union(*(convert(w) for w in compute(env))))
            except Unjudged:
                expected.append(None)
    return [text for text, _, _ in expressions], inputs, expected


def allowed(words, got):
    """whether a written word is one the specification allows (None: too many to judge)"""
    return words is None or got in words or (NAN in words and is_nan(got))
