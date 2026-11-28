/// Exact IEEE-754 binary64 software floating-point helpers in Metal Shading Language.
/// Operates on `ulong` bit patterns (`[63]` sign, `[62:52]` biased exp 1023, `[51:0]` mantissa).
pub const MSL_SOFT_FP64_HELPERS: &str = r#"
// === IEEE-754 Binary64 Soft-FP64 Helpers ===
constant ulong _F64_SIGN_MASK = 0x8000000000000000ul;
constant ulong _F64_EXP_MASK  = 0x7FF0000000000000ul;
constant ulong _F64_MANT_MASK = 0x000FFFFFFFFFFFFFul;
constant ulong _F64_IMP_BIT   = 0x0010000000000000ul;
constant ulong _F64_QNAN      = 0x7FF8000000000000ul;

inline bool _f64_isnan(ulong x) {
    return (x & _F64_EXP_MASK) == _F64_EXP_MASK && (x & _F64_MANT_MASK) != 0ul;
}

inline bool _f64_isinf(ulong x) {
    return (x & ~_F64_SIGN_MASK) == _F64_EXP_MASK;
}

inline bool _f64_iszero(ulong x) {
    return (x & ~_F64_SIGN_MASK) == 0ul;
}

inline ulong _f64_abs(ulong x) { return x & ~_F64_SIGN_MASK; }
inline ulong _f64_neg(ulong x) { return x ^ _F64_SIGN_MASK; }

// Round a 128-bit positive normalized-or-subnormal significand `(sig_hi:sig_lo)` where bit 62 of sig_hi
// corresponds to value 1.0 * 2^exp (wait: let us use sig positioned so bit 55 of `sig` is 1.0,
// i.e., 3 guard/round/sticky bits in bits [2:0]!).
inline ulong _f64_pack_round_rne(ulong sign, int exp, ulong sig) {
    // `sig` has hidden 1 at bit 55 (when normalized), guard at bit 2, round at bit 1, sticky at bit 0.
    if (sig == 0ul) return sign;
    while (sig >= (1ul << 56)) {
        ulong sticky = sig & 1ul;
        sig = (sig >> 1) | sticky;
        exp += 1;
    }
    while (sig != 0ul && sig < (1ul << 55) && exp > 1) {
        sig <<= 1;
        exp -= 1;
    }
    if (exp <= 0) {
        int shift = 1 - exp;
        if (shift >= 63) {
            return sign;
        }
        ulong mask = (1ul << shift) - 1ul;
        ulong sticky = ((sig & mask) != 0ul) ? 1ul : 0ul;
        sig = (sig >> shift) | sticky;
        exp = 0;
    }
    // Round to nearest, ties to even using bits [2:0]
    ulong grs = sig & 7ul;
    ulong mant = sig >> 3;
    if (grs > 4ul || (grs == 4ul && (mant & 1ul) != 0ul)) {
        mant += 1ul;
        if (mant == (1ul << 53)) {
            mant >>= 1;
            exp += 1;
        } else if (exp == 0 && mant == (1ul << 52)) {
            exp = 1;
        }
    }
    if (exp >= 0x7FF) {
        return sign | _F64_EXP_MASK;
    }
    return sign | ((ulong)(exp & 0x7FF) << 52) | (mant & _F64_MANT_MASK);
}

inline void _f64_unpack(ulong x, thread ulong &sign, thread int &exp, thread ulong &sig) {
    sign = x & _F64_SIGN_MASK;
    int e = (int)((x >> 52) & 0x7FFul);
    ulong m = x & _F64_MANT_MASK;
    if (e == 0) {
        if (m == 0ul) {
            exp = 0;
            sig = 0ul;
        } else {
            int lz = clz(m) - 11; // m has 52 bits; shift so bit 52 becomes implicit bit
            sig = (m << lz) << 3;
            exp = 1 - lz;
        }
    } else {
        exp = e;
        sig = (m | _F64_IMP_BIT) << 3;
    }
}

inline ulong _f64_add_sub(ulong a, ulong b, bool is_sub) {
    if (is_sub) b ^= _F64_SIGN_MASK;
    if (_f64_isnan(a) || _f64_isnan(b)) return _F64_QNAN;
    ulong sa = a & _F64_SIGN_MASK;
    ulong sb = b & _F64_SIGN_MASK;
    if (_f64_isinf(a)) {
        if (_f64_isinf(b) && sa != sb) return _F64_QNAN;
        return a;
    }
    if (_f64_isinf(b)) return b;
    if (_f64_iszero(a) && _f64_iszero(b)) return (sa == sb) ? a : 0ul;
    if (_f64_iszero(a)) return b;
    if (_f64_iszero(b)) return a;

    ulong sigA, sigB, signA, signB;
    int expA, expB;
    _f64_unpack(a, signA, expA, sigA);
    _f64_unpack(b, signB, expB, sigB);

    // Ensure |A| >= |B|
    if (expA < expB || (expA == expB && sigA < sigB)) {
        ulong ts = signA; signA = signB; signB = ts;
        int te = expA; expA = expB; expB = te;
        ulong tg = sigA; sigA = sigB; sigB = tg;
    }

    int diff = expA - expB;
    if (diff > 60) {
        sigB = (sigB != 0ul) ? 1ul : 0ul;
    } else if (diff > 0) {
        ulong mask = (1ul << diff) - 1ul;
        ulong sticky = ((sigB & mask) != 0ul) ? 1ul : 0ul;
        sigB = (sigB >> diff) | sticky;
    }

    if (signA == signB) {
        return _f64_pack_round_rne(signA, expA, sigA + sigB);
    } else {
        ulong r = sigA - sigB;
        if (r == 0ul) return 0ul;
        int lz = clz(r) - 8; // bit 55 target -> 63 - 55 = 8
        if (lz > 0) {
            r <<= lz;
            expA -= lz;
        }
        return _f64_pack_round_rne(signA, expA, r);
    }
}

inline ulong _f64_add(ulong a, ulong b) { return _f64_add_sub(a, b, false); }
inline ulong _f64_sub(ulong a, ulong b) { return _f64_add_sub(a, b, true); }

inline void _u64_mul128(ulong a, ulong b, thread ulong &hi, thread ulong &lo) {
    ulong a0 = a & 0xFFFFFFFFul, a1 = a >> 32;
    ulong b0 = b & 0xFFFFFFFFul, b1 = b >> 32;
    ulong p00 = a0 * b0;
    ulong p01 = a0 * b1;
    ulong p10 = a1 * b0;
    ulong p11 = a1 * b1;
    ulong mid = (p00 >> 32) + (p01 & 0xFFFFFFFFul) + (p10 & 0xFFFFFFFFul);
    lo = (p00 & 0xFFFFFFFFul) | (mid << 32);
    hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

inline ulong _f64_mul(ulong a, ulong b) {
    if (_f64_isnan(a) || _f64_isnan(b)) return _F64_QNAN;
    ulong sign = (a ^ b) & _F64_SIGN_MASK;
    if (_f64_isinf(a) || _f64_isinf(b)) {
        if (_f64_iszero(a) || _f64_iszero(b)) return _F64_QNAN;
        return sign | _F64_EXP_MASK;
    }
    if (_f64_iszero(a) || _f64_iszero(b)) return sign;

    ulong signA, signB, sigA, sigB;
    int expA, expB;
    _f64_unpack(a, signA, expA, sigA);
    _f64_unpack(b, signB, expB, sigB);
    // Shift out 3 guard bits from sigA, sigB -> 53-bit significands (bit 52 is implicit 1)
    ulong mA = sigA >> 3;
    ulong mB = sigB >> 3;
    ulong hi, lo;
    _u64_mul128(mA, mB, hi, lo);
    // Product is 105 or 106 bits (implicit 1 at bit 104 or 105).
    // Place bit 104 at bit 55 (need >> 49) or if bit 105 set, >> 50 with exp + 1.
    // Bit 104 is bit 40 of hi (`104 - 64 = 40`).
    int exp = expA + expB - 1023;
    int shift = ((hi & (1ul << 41)) != 0ul) ? 42 : 41; // wait: shift of 105-bit product to bit 55:
    // Actually hi contains bits [127:64]; bit 104 is hi bit 40. We want hi bit 40 -> result bit 55 => left shift 15, plus lo >> 49!
    ulong sig;
    if ((hi & (1ul << 41)) != 0ul) {
        exp += 1;
        ulong sticky = ((lo & ((1ul << 50) - 1ul)) != 0ul) ? 1ul : 0ul;
        sig = (hi << 14) | (lo >> 50) | sticky;
    } else {
        ulong sticky = ((lo & ((1ul << 49) - 1ul)) != 0ul) ? 1ul : 0ul;
        sig = (hi << 15) | (lo >> 49) | sticky;
    }
    (void)shift;
    return _f64_pack_round_rne(sign, exp, sig);
}

inline ulong _f64_fma(ulong a, ulong b, ulong c) {
    if (_f64_isnan(a) || _f64_isnan(b) || _f64_isnan(c)) return _F64_QNAN;
    ulong signP = (a ^ b) & _F64_SIGN_MASK;
    if (_f64_isinf(a) || _f64_isinf(b)) {
        if (_f64_iszero(a) || _f64_iszero(b)) return _F64_QNAN;
        if (_f64_isinf(c) && (c & _F64_SIGN_MASK) != signP) return _F64_QNAN;
        return signP | _F64_EXP_MASK;
    }
    if (_f64_isinf(c)) return c;
    if (_f64_iszero(a) || _f64_iszero(b)) {
        if (_f64_iszero(c)) return (signP == (c & _F64_SIGN_MASK)) ? c : 0ul;
        return c;
    }
    if (_f64_iszero(c)) return _f64_mul(a, b);

    ulong signA, signB, sigA, sigB;
    int expA, expB;
    _f64_unpack(a, signA, expA, sigA);
    _f64_unpack(b, signB, expB, sigB);
    ulong signC, sigC;
    int expC;
    _f64_unpack(c, signC, expC, sigC);

    ulong p_hi, p_lo;
    _u64_mul128(sigA >> 3, sigB >> 3, p_hi, p_lo);
    int expP = expA + expB - 1023;
    // Normalize p_hi:p_lo so bit 105 (hi bit 41) is 1, or bit 104 (hi bit 40) is 1 -> normalize to hi bit 62 (shift left by 21 or 22)
    int norm_shift = ((p_hi & (1ul << 41)) != 0ul) ? 21 : 22;
    if ((p_hi & (1ul << 41)) != 0ul) expP += 1;
    p_hi = (p_hi << norm_shift) | (p_lo >> (64 - norm_shift));
    p_lo = p_lo << norm_shift;
    // Now implicit 1 of product is at bit 126 (p_hi bit 62).

    // Put C into c_hi:c_lo with implicit 1 at bit 126 (sigC has implicit 1 at bit 55 -> << 7 on c_hi, c_lo = 0)
    ulong c_hi = sigC << 7;
    ulong c_lo = 0ul;

    // Ensure |P| >= |C| by swapping if needed
    ulong res_sign = signP;
    int expRes = expP;
    if (expP < expC || (expP == expC && (p_hi < c_hi || (p_hi == c_hi && p_lo < c_lo)))) {
        res_sign = signC;
        expRes = expC;
        expC = expP;
        ulong th = p_hi; p_hi = c_hi; c_hi = th;
        ulong tl = p_lo; p_lo = c_lo; c_lo = tl;
        ulong ts = signP; signP = signC; signC = ts;
    }

    int diff = expRes - expC;
    if (diff >= 127) {
        c_hi = 0ul;
        c_lo = 1ul;
    } else if (diff >= 64) {
        int s = diff - 64;
        ulong lost = c_lo | (s > 0 ? (c_hi & ((1ul << s) - 1ul)) : 0ul);
        c_lo = (c_hi >> s) | (lost != 0ul ? 1ul : 0ul);
        c_hi = 0ul;
    } else if (diff > 0) {
        ulong lost = c_lo & ((1ul << diff) - 1ul);
        c_lo = (c_hi << (64 - diff)) | (c_lo >> diff) | (lost != 0ul ? 1ul : 0ul);
        c_hi = c_hi >> diff;
    }

    ulong r_hi, r_lo;
    if (signP == signC) {
        r_lo = p_lo + c_lo;
        ulong carry = (r_lo < p_lo) ? 1ul : 0ul;
        r_hi = p_hi + c_hi + carry;
        if (r_hi < p_hi || (r_hi == p_hi && carry != 0ul && c_hi == ~0ul)) {
            ulong st = r_lo & 1ul;
            r_lo = (r_hi << 63) | (r_lo >> 1) | st;
            r_hi = (1ul << 63) | (r_hi >> 1);
            expRes += 1;
        }
    } else {
        ulong borrow = (p_lo < c_lo) ? 1ul : 0ul;
        r_lo = p_lo - c_lo;
        r_hi = p_hi - c_hi - borrow;
        if (r_hi == 0ul && r_lo == 0ul) return 0ul;
        if (r_hi == 0ul) {
            r_hi = r_lo;
            r_lo = 0ul;
            expRes -= 64;
        }
        int lz = clz(r_hi) - 1; // target bit 62
        if (lz > 0) {
            r_hi = (r_hi << lz) | (r_lo >> (64 - lz));
            r_lo <<= lz;
            expRes -= lz;
        } else if (lz < 0) {
            ulong st = r_lo & 1ul;
            r_lo = (r_hi << 63) | (r_lo >> 1) | st;
            r_hi >>= 1;
            expRes += 1;
        }
    }
    // Convert r_hi:r_lo (bit 62 of r_hi is 1.0) into 56-bit sig (bit 55 is 1.0) -> >> 7
    ulong sticky = ((r_lo != 0ul) || ((r_hi & 0x7Ful) != 0ul)) ? 1ul : 0ul;
    ulong final_sig = (r_hi >> 7) | sticky;
    return _f64_pack_round_rne(res_sign, expRes, final_sig);
}

inline ulong _f64_div(ulong a, ulong b) {
    if (_f64_isnan(a) || _f64_isnan(b)) return _F64_QNAN;
    ulong sign = (a ^ b) & _F64_SIGN_MASK;
    if (_f64_isinf(a)) {
        if (_f64_isinf(b)) return _F64_QNAN;
        return sign | _F64_EXP_MASK;
    }
    if (_f64_isinf(b)) return sign;
    if (_f64_iszero(b)) {
        if (_f64_iszero(a)) return _F64_QNAN;
        return sign | _F64_EXP_MASK;
    }
    if (_f64_iszero(a)) return sign;

    ulong signA, signB, sigA, sigB;
    int expA, expB;
    _f64_unpack(a, signA, expA, sigA);
    _f64_unpack(b, signB, expB, sigB);

    ulong rem = sigA >> 3; // 53-bit normalized
    ulong div = sigB >> 3;
    int exp = expA - expB + 1023;
    if (rem < div) {
        rem <<= 1;
        exp -= 1;
    }
    // Restoring binary division for 56 quotient bits (53 mantissa + 3 guard/round)
    ulong q = 0ul;
    for (int i = 0; i < 56; ++i) {
        q <<= 1;
        if (rem >= div) {
            rem -= div;
            q |= 1ul;
        }
        rem <<= 1;
    }
    if (rem != 0ul) q |= 1ul; // sticky
    return _f64_pack_round_rne(sign, exp, q);
}

inline ulong _f64_rcp(ulong b) {
    return _f64_div(0x3FF0000000000000ul, b);
}

inline ulong _f64_sqrt(ulong a) {
    if (_f64_isnan(a)) return _F64_QNAN;
    if (_f64_iszero(a)) return a;
    if ((a & _F64_SIGN_MASK) != 0ul) return _F64_QNAN;
    if (_f64_isinf(a)) return a;

    ulong signA, sigA;
    int expA;
    _f64_unpack(a, signA, expA, sigA);
    int unb = expA - 1023;
    ulong rem_hi = 0ul;
    ulong rem_lo = (sigA >> 3); // 53-bit (bit 52 is 1)
    if ((unb & 1) != 0) {
        rem_lo <<= 1;
        unb -= 1;
    }
    int exp = (unb >> 1) + 1023;
    // Shift rem_lo left so bit 52 (or 53) aligns to 112-bit radicand for 56-bit root
    // Actually bit-by-bit digit-recurrence sqrt in 128-bit:
    // Start with 56 iterations, shifting 2 bits per step into `acc` (starting with rem_lo at bits [53:0] -> align top 2 bits)
    rem_hi = rem_lo << 10; // puts bit 53 at bit 63, bit 52 at bit 62 of rem_hi
    rem_lo = 0ul;
    ulong acc = 0ul;
    ulong q = 0ul;
    for (int i = 0; i < 56; ++i) {
        acc = (acc << 2) | (rem_hi >> 62);
        rem_hi = (rem_hi << 2) | (rem_lo >> 62);
        rem_lo <<= 2;
        ulong test = (q << 2) | 1ul;
        q <<= 1;
        if (acc >= test) {
            acc -= test;
            q |= 1ul;
        }
    }
    if (acc != 0ul || rem_hi != 0ul) q |= 1ul;
    return _f64_pack_round_rne(0ul, exp, q);
}

inline ulong _f64_from_f32(float f) {
    uint bits = as_type<uint>(f);
    ulong sign = ((ulong)(bits >> 31)) << 63;
    uint e = (bits >> 23) & 0xFFu;
    uint m = bits & 0x7FFFFFu;
    if (e == 0xFFu) {
        return (m != 0u) ? _F64_QNAN : (sign | _F64_EXP_MASK);
    }
    if (e == 0u) {
        if (m == 0u) return sign;
        int lz = clz(m) - 8; // bit 23 target -> 31 - 23 = 8
        ulong mant = ((ulong)(m << lz) & 0x7FFFFFul) << 29;
        int exp = (1 - 127 - lz) + 1023;
        return sign | ((ulong)exp << 52) | mant;
    }
    ulong exp = (ulong)((int)e - 127 + 1023);
    ulong mant = ((ulong)m) << 29;
    return sign | (exp << 52) | mant;
}

inline float _f64_to_f32(ulong a) {
    if (_f64_isnan(a)) return as_type<float>(0x7FC00000u);
    uint sign = (uint)((a >> 32) & 0x80000000u);
    if (_f64_isinf(a)) return as_type<float>(sign | 0x7F800000u);
    if (_f64_iszero(a)) return as_type<float>(sign);

    ulong signA, sigA;
    int expA;
    _f64_unpack(a, signA, expA, sigA);
    int e32 = expA - 1023 + 127;
    // sigA has bit 55 as implicit 1. Keep 24+3 = 27 bits: >> 29, with sticky
    ulong sticky = ((sigA & ((1ul << 29) - 1ul)) != 0ul) ? 1ul : 0ul;
    uint s32 = (uint)((sigA >> 29) | sticky);
    if (e32 <= 0) {
        int sh = 1 - e32;
        if (sh >= 30) return as_type<float>(sign);
        uint mask = (1u << sh) - 1u;
        s32 = (s32 >> sh) | (((s32 & mask) != 0u) ? 1u : 0u);
        e32 = 0;
    }
    uint grs = s32 & 7u;
    uint mant = s32 >> 3;
    if (grs > 4u || (grs == 4u && (mant & 1u) != 0u)) {
        mant += 1u;
        if (mant == (1u << 24)) {
            mant >>= 1;
            e32 += 1;
        } else if (e32 == 0 && mant == (1u << 23)) {
            e32 = 1;
        }
    }
    if (e32 >= 0xFF) return as_type<float>(sign | 0x7F800000u);
    return as_type<float>(sign | ((uint)e32 << 23) | (mant & 0x7FFFFFu));
}

inline ulong _f64_from_u64(ulong v) {
    if (v == 0ul) return 0ul;
    int lz = clz(v);
    int exp = (63 - lz) + 1023;
    ulong shifted = v << lz; // MSB at bit 63
    // bit 63 -> bit 55 (>> 8), with sticky from lower 8 bits
    ulong sticky = ((shifted & 0xFFul) != 0ul) ? 1ul : 0ul;
    ulong sig = (shifted >> 8) | sticky;
    return _f64_pack_round_rne(0ul, exp, sig);
}

inline ulong _f64_from_s64(long v) {
    if (v == 0l) return 0ul;
    ulong sign = (v < 0l) ? _F64_SIGN_MASK : 0ul;
    ulong u = (v < 0l) ? (ulong)(-(v + 1l)) + 1ul : (ulong)v;
    return sign | _f64_from_u64(u);
}

inline long _f64_to_s64(ulong a, bool round_nearest) {
    if (_f64_isnan(a) || _f64_iszero(a)) return 0l;
    ulong sign = a & _F64_SIGN_MASK;
    int e = (int)((a >> 52) & 0x7FFul) - 1023;
    if (e < 0) {
        if (!round_nearest) return 0l;
        // e == -1: |a| in [0.5, 1.0)
        if (e == -1 && (a & _F64_MANT_MASK) != 0ul) return (sign != 0ul) ? -1l : 1l;
        return 0l;
    }
    if (e >= 63) {
        return (sign != 0ul) ? (-9223372036854775807l - 1l) : 9223372036854775807l;
    }
    ulong mant = (a & _F64_MANT_MASK) | _F64_IMP_BIT;
    ulong mag;
    if (e >= 52) {
        mag = mant << (e - 52);
    } else {
        int sh = 52 - e;
        mag = mant >> sh;
        if (round_nearest) {
            ulong half_bit = 1ul << (sh - 1);
            ulong rem = mant & ((1ul << sh) - 1ul);
            if (rem > half_bit || (rem == half_bit && (mag & 1ul) != 0ul)) mag += 1ul;
        }
    }
    return (sign != 0ul) ? -(long)mag : (long)mag;
}

inline ulong _f64_to_u64(ulong a, bool round_nearest) {
    if (_f64_isnan(a) || _f64_iszero(a) || (a & _F64_SIGN_MASK) != 0ul) return 0ul;
    int e = (int)((a >> 52) & 0x7FFul) - 1023;
    if (e < 0) {
        if (round_nearest && e == -1 && (a & _F64_MANT_MASK) != 0ul) return 1ul;
        return 0ul;
    }
    if (e >= 64) return ~0ul;
    ulong mant = (a & _F64_MANT_MASK) | _F64_IMP_BIT;
    if (e >= 52) return mant << (e - 52);
    int sh = 52 - e;
    ulong mag = mant >> sh;
    if (round_nearest) {
        ulong half_bit = 1ul << (sh - 1);
        ulong rem = mant & ((1ul << sh) - 1ul);
        if (rem > half_bit || (rem == half_bit && (mag & 1ul) != 0ul)) mag += 1ul;
    }
    return mag;
}

inline ulong _f64_round_int(ulong a, int mode) {
    // mode: 0=rni, 1=rzi (trunc), 2=rmi (floor), 3=rpi (ceil)
    if (_f64_isnan(a)) return _F64_QNAN;
    if (_f64_isinf(a) || _f64_iszero(a)) return a;
    ulong sign = a & _F64_SIGN_MASK;
    int e = (int)((a >> 52) & 0x7FFul) - 1023;
    if (e >= 52) return a;
    if (e < 0) {
        if (mode == 1) return sign;
        if (mode == 2) return (sign != 0ul) ? 0xBFF0000000000000ul : 0ul;
        if (mode == 3) return (sign != 0ul) ? _F64_SIGN_MASK : 0x3FF0000000000000ul;
        // rni
        if (e == -1 && (a & _F64_MANT_MASK) != 0ul) return sign | 0x3FF0000000000000ul;
        return sign;
    }
    ulong frac_mask = (1ul << (52 - e)) - 1ul;
    ulong frac = a & frac_mask;
    if (frac == 0ul) return a;
    ulong res = a & ~frac_mask;
    bool inc = false;
    if (mode == 0) {
        ulong half_bit = 1ul << (51 - e);
        if (frac > half_bit || (frac == half_bit && ((res >> (52 - e)) & 1ul) != 0ul)) inc = true;
    } else if (mode == 2 && sign != 0ul) {
        inc = true;
    } else if (mode == 3 && sign == 0ul) {
        inc = true;
    }
    if (inc) res += (1ul << (52 - e));
    return res;
}

inline int _f64_cmp_ordered(ulong a, ulong b) {
    // returns -1 if a < b, 0 if a == b, 1 if a > b, 2 if unordered
    if (_f64_isnan(a) || _f64_isnan(b)) return 2;
    if (_f64_iszero(a) && _f64_iszero(b)) return 0;
    bool negA = (a & _F64_SIGN_MASK) != 0ul;
    bool negB = (b & _F64_SIGN_MASK) != 0ul;
    if (negA != negB) return negA ? -1 : 1;
    if (a == b) return 0;
    if (negA) return (a > b) ? -1 : 1;
    return (a < b) ? -1 : 1;
}

inline bool _f64_setp(ulong a, ulong b, int op) {
    // op: 0=eq,1=ne,2=lt,3=le,4=gt,5=ge, 8=equ,9=neu,10=ltu,11=leu,12=gtu,13=geu, 6=num, 7=nan
    int c = _f64_cmp_ordered(a, b);
    bool unord = (c == 2);
    switch (op) {
        case 0: return !unord && c == 0;
        case 1: return !unord && c != 0;
        case 2: return !unord && c < 0;
        case 3: return !unord && c <= 0;
        case 4: return !unord && c > 0;
        case 5: return !unord && c >= 0;
        case 6: return !unord;
        case 7: return unord;
        case 8: return unord || c == 0;
        case 9: return unord || c != 0;
        case 10: return unord || c < 0;
        case 11: return unord || c <= 0;
        case 12: return unord || c > 0;
        case 13: return unord || c >= 0;
        default: return false;
    }
}

inline ulong _f64_min(ulong a, ulong b) {
    if (_f64_isnan(a) && _f64_isnan(b)) return _F64_QNAN;
    if (_f64_isnan(a)) return b;
    if (_f64_isnan(b)) return a;
    if (_f64_iszero(a) && _f64_iszero(b)) return ((a | b) & _F64_SIGN_MASK) != 0ul ? _F64_SIGN_MASK : 0ul;
    return (_f64_cmp_ordered(a, b) <= 0) ? a : b;
}

inline ulong _f64_max(ulong a, ulong b) {
    if (_f64_isnan(a) && _f64_isnan(b)) return _F64_QNAN;
    if (_f64_isnan(a)) return b;
    if (_f64_isnan(b)) return a;
    if (_f64_iszero(a) && _f64_iszero(b)) return ((a & b) & _F64_SIGN_MASK) != 0ul ? _F64_SIGN_MASK : 0ul;
    return (_f64_cmp_ordered(a, b) >= 0) ? a : b;
}
"#;
