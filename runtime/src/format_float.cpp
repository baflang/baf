#include "format_float_tables.hpp"
#include "format_internal.hpp"
#include "baf_runtime.h"

#include <cstdint>

namespace baf_format_detail {

namespace {

// The exact decimal value of a finite double, d[0].d[1]d[2]... x 10^(dp-1).
// Every binary fraction has a finite decimal expansion: at most 767 significant
// digits, for subnormals.
struct ExactDecimal {
    char d[800];
    int n = 0;  // No leading zeros; zero has none.
    int dp = 0; // Digits before the decimal point.
};

// Little-endian base 2^32 integer, large enough for 2^1024 and for 2^53 * 5^1074.
struct BigNat {
    uint32_t w[84];
    int len = 0;

    void mul_small(uint32_t m) {
        uint64_t carry = 0;
        for (int i = 0; i < len; ++i) {
            const uint64_t t = static_cast<uint64_t>(w[i]) * m + carry;
            w[i] = static_cast<uint32_t>(t);
            carry = t >> 32;
        }
        if (carry != 0) {
            w[len++] = static_cast<uint32_t>(carry);
        }
    }

    // Divides in place and returns the remainder.
    uint32_t div_small(uint32_t q) {
        uint64_t rem = 0;
        for (int i = len - 1; i >= 0; --i) {
            const uint64_t cur = (rem << 32) | w[i];
            w[i] = static_cast<uint32_t>(cur / q);
            rem = cur % q;
        }
        while (len > 0 && w[len - 1] == 0) {
            --len;
        }
        return static_cast<uint32_t>(rem);
    }
};

void exact_decimal(uint64_t exp_bits, uint64_t frac_bits, ExactDecimal& out) {
    out.n = 0;
    out.dp = 0;
    uint64_t mant = frac_bits;
    int e2 = -1074; // value = mant * 2^e2
    if (exp_bits != 0) {
        mant |= 1ULL << 52;
        e2 = static_cast<int>(exp_bits) - 1075;
    }
    if (mant == 0) {
        return;
    }
    // Drop factors of two so the integer below is as small as possible.
    const int tz = __builtin_ctzll(mant);
    mant >>= tz;
    e2 += tz;

    BigNat big;
    big.w[0] = static_cast<uint32_t>(mant);
    big.w[1] = static_cast<uint32_t>(mant >> 32);
    big.len = big.w[1] != 0 ? 2 : 1;
    int dec_shift = 0; // value = big * 10^dec_shift
    if (e2 >= 0) {
        for (int k = e2; k > 0; k -= 31) {
            big.mul_small(1U << (k < 31 ? k : 31));
        }
    } else {
        // m * 2^-k = m * 5^k / 10^k
        dec_shift = e2;
        for (int k = -e2; k > 0; k -= 13) {
            uint32_t p = 1;
            for (int i = 0; i < (k < 13 ? k : 13); ++i) {
                p *= 5;
            }
            big.mul_small(p);
        }
    }

    // Peel off nine digits at a time, least significant first.
    char rev[800];
    int rn = 0;
    while (big.len > 0) {
        uint32_t chunk = big.div_small(1000000000U);
        const int count = big.len > 0 ? 9 : 0;
        int i = 0;
        while ((count != 0 && i < count) || (count == 0 && chunk != 0)) {
            rev[rn++] = static_cast<char>('0' + chunk % 10);
            chunk /= 10;
            ++i;
        }
    }
    int trailing = 0;
    while (trailing < rn && rev[trailing] == '0') {
        ++trailing;
    }
    for (int i = rn - 1; i >= trailing; --i) {
        out.d[out.n++] = rev[i];
    }
    out.dp = rn + dec_shift;
}

// Rounds to the first keep digits, half to even on the exact value. keep may be
// zero or negative, when the rounding position lies left of every digit.
void round_decimal(ExactDecimal& x, int keep) {
    if (keep >= x.n) {
        return;
    }
    if (keep < 0) {
        x.n = 0;
        return;
    }
    const char c = x.d[keep];
    bool up = c > '5';
    if (c == '5') {
        // Trailing zeros were stripped, so any later digit makes it more than half.
        const bool exact_half = keep + 1 == x.n;
        up = !exact_half || (keep > 0 && ((x.d[keep - 1] - '0') & 1) != 0);
    }
    x.n = keep;
    if (up) {
        int i = keep - 1;
        while (i >= 0 && x.d[i] == '9') {
            --i;
        }
        if (i < 0) {
            x.d[0] = '1';
            x.n = 1;
            ++x.dp;
            return;
        }
        ++x.d[i];
        x.n = i + 1;
    }
    while (x.n > 0 && x.d[x.n - 1] == '0') {
        --x.n;
    }
}

int pow5bits(int e) {
    return (e == 0) ? 1 : (((e * 1217359) >> 19) + 1);
}

int log10_pow2(int e) {
    return (e * 78913) >> 18;
}

int log10_pow5(int e) {
    return (e * 732923) >> 20;
}

int pow5_factor(uint64_t value) {
    int count = 0;
    for (;;) {
        const uint64_t q = value / 5;
        const uint64_t r = value % 5;
        if (r != 0) {
            break;
        }
        value = q;
        ++count;
    }
    return count;
}

bool multiple_of_power_of_5(uint64_t value, int p) {
    return pow5_factor(value) >= p;
}

bool multiple_of_power_of_2(uint64_t value, int p) {
    return (value & ((1ULL << p) - 1)) == 0;
}

uint64_t mul_shift_64(uint64_t m, const uint64_t* mul, int j) {
    const __uint128_t b0 = static_cast<__uint128_t>(m) * mul[0];
    const __uint128_t b2 = static_cast<__uint128_t>(m) * mul[1];
    const __uint128_t sum = (b0 >> 64) + b2;
    return static_cast<uint64_t>(sum >> (j - 64));
}

struct RyuDecimal {
    char digits[20];
    int len;
    int exp10;
};

RyuDecimal double_to_shortest_digits(uint64_t ieee_exp, uint64_t ieee_mant) {
    int e2;
    uint64_t m2;
    if (ieee_exp == 0) {
        e2 = 1 - 1023 - 52 - 2;
        m2 = ieee_mant;
    } else {
        e2 = static_cast<int>(ieee_exp) - 1023 - 52 - 2;
        m2 = (1ULL << 52) | ieee_mant;
    }
    const bool accept_bounds = (m2 & 1ULL) == 0;
    const uint64_t mv = 4 * m2;
    const uint32_t mm_shift = (ieee_mant != 0 || ieee_exp <= 1) ? 1U : 0U;

    uint64_t vr = 0;
    uint64_t vp = 0;
    uint64_t vm = 0;
    int e10 = 0;
    bool vr_is_trailing_zeros = false;
    bool vm_is_trailing_zeros = false;

    if (e2 >= 0) {
        const int q = log10_pow2(e2) - (e2 > 3 ? 1 : 0);
        e10 = q;
        const int k = 125 + pow5bits(q) - 1;
        const int i = -e2 + q + k;
        vr = mul_shift_64(mv, kDoublePow5InvSplit[q], i);
        vp = mul_shift_64(mv + 2, kDoublePow5InvSplit[q], i);
        vm = mul_shift_64(mv - 1 - mm_shift, kDoublePow5InvSplit[q], i);
        if (q <= 21) {
            if (mv % 5 == 0) {
                vr_is_trailing_zeros = multiple_of_power_of_5(mv, q);
            } else if (accept_bounds) {
                vm_is_trailing_zeros = multiple_of_power_of_5(mv - 1 - mm_shift, q);
            } else {
                vp -= multiple_of_power_of_5(mv + 2, q) ? 1ULL : 0ULL;
            }
        }
    } else {
        const int q = log10_pow5(-e2) - (-e2 > 1 ? 1 : 0);
        e10 = q + e2;
        const int i = -e2 - q;
        const int k = pow5bits(i) - 125;
        const int j = q - k;
        vr = mul_shift_64(mv, kDoublePow5Split[i], j);
        vp = mul_shift_64(mv + 2, kDoublePow5Split[i], j);
        vm = mul_shift_64(mv - 1 - mm_shift, kDoublePow5Split[i], j);
        if (q <= 1) {
            vr_is_trailing_zeros = true;
            if (accept_bounds) {
                vm_is_trailing_zeros = (mm_shift == 1);
            } else {
                --vp;
            }
        } else if (q < 63) {
            vr_is_trailing_zeros = multiple_of_power_of_2(mv, q);
        }
    }

    uint64_t output = 0;
    if (vm_is_trailing_zeros || vr_is_trailing_zeros) {
        uint8_t last_removed_digit = 0;
        for (;;) {
            const uint64_t vp_div10 = vp / 10;
            const uint64_t vm_div10 = vm / 10;
            if (vp_div10 <= vm_div10) {
                break;
            }
            const uint64_t vm_mod10 = vm % 10;
            const uint64_t vr_div10 = vr / 10;
            const uint64_t vr_mod10 = vr % 10;
            vm_is_trailing_zeros &= (vm_mod10 == 0);
            vr_is_trailing_zeros &= (last_removed_digit == 0);
            last_removed_digit = static_cast<uint8_t>(vr_mod10);
            vr = vr_div10;
            vp = vp_div10;
            vm = vm_div10;
            ++e10;
        }
        if (vm_is_trailing_zeros) {
            for (;;) {
                const uint64_t vm_div10 = vm / 10;
                const uint64_t vm_mod10 = vm % 10;
                if (vm_mod10 != 0) {
                    break;
                }
                const uint64_t vp_div10 = vp / 10;
                const uint64_t vr_div10 = vr / 10;
                const uint64_t vr_mod10 = vr % 10;
                vr_is_trailing_zeros &= (last_removed_digit == 0);
                last_removed_digit = static_cast<uint8_t>(vr_mod10);
                vr = vr_div10;
                vp = vp_div10;
                vm = vm_div10;
                ++e10;
            }
        }
        if (vr_is_trailing_zeros && last_removed_digit == 5 && (vr % 2 == 0)) {
            last_removed_digit = 4;
        }
        const bool round_up =
            (vr == vm && (!accept_bounds || !vm_is_trailing_zeros)) || (last_removed_digit >= 5);
        output = vr + (round_up ? 1ULL : 0ULL);
    } else {
        bool round_up = false;
        const uint64_t vp_div100 = vp / 100;
        const uint64_t vm_div100 = vm / 100;
        if (vp_div100 > vm_div100) {
            const uint64_t vr_div100 = vr / 100;
            const uint64_t vr_mod100 = vr % 100;
            round_up = (vr_mod100 >= 50);
            vr = vr_div100;
            vp = vp_div100;
            vm = vm_div100;
            e10 += 2;
        }
        for (;;) {
            const uint64_t vp_div10 = vp / 10;
            const uint64_t vm_div10 = vm / 10;
            if (vp_div10 <= vm_div10) {
                break;
            }
            const uint64_t vr_div10 = vr / 10;
            const uint64_t vr_mod10 = vr % 10;
            round_up = (vr_mod10 >= 5);
            vr = vr_div10;
            vp = vp_div10;
            vm = vm_div10;
            ++e10;
        }
        output = vr + ((vr == vm || round_up) ? 1ULL : 0ULL);
    }

    RyuDecimal res{};
    char rev[20];
    int rlen = 0;
    uint64_t tmp = output;
    do {
        rev[rlen++] = static_cast<char>('0' + (tmp % 10));
        tmp /= 10;
    } while (tmp > 0);
    for (int i = 0; i < rlen; ++i) {
        res.digits[i] = rev[rlen - 1 - i];
    }
    res.len = rlen;
    res.exp10 = e10 + rlen - 1;
    return res;
}

template <typename PushFn>
void append_exponent(PushFn&& push_ch, char exp_ch, int exp10) {
    push_ch(exp_ch);
    const int eabs = (exp10 < 0) ? -exp10 : exp10;
    push_ch((exp10 < 0) ? '-' : '+');
    if (eabs >= 100) {
        push_ch(static_cast<char>('0' + (eabs / 100)));
        push_ch(static_cast<char>('0' + ((eabs / 10) % 10)));
        push_ch(static_cast<char>('0' + (eabs % 10)));
    } else {
        push_ch(static_cast<char>('0' + (eabs / 10)));
        push_ch(static_cast<char>('0' + (eabs % 10)));
    }
}

int format_shortest_body(uint64_t exp_bits, uint64_t frac_bits, bool is_zero, char verb,
                         char* out, int out_cap) {
    int out_len = 0;
    auto push_ch = [&](char ch) {
        if (out_len < out_cap) {
            out[out_len++] = ch;
        }
    };

    const char exp_ch = (verb == 'E' || verb == 'G') ? 'E' : 'e';
    if (is_zero) {
        push_ch('0');
        if (verb == 'e' || verb == 'E') {
            append_exponent(push_ch, exp_ch, 0);
        }
        return out_len;
    }

    const RyuDecimal d = double_to_shortest_digits(exp_bits, frac_bits);
    const bool use_exp = (verb == 'e' || verb == 'E') ||
                         (verb != 'f' && (d.exp10 < -4 || d.exp10 >= 6));
    if (use_exp) {
        push_ch(d.digits[0]);
        if (d.len > 1) {
            push_ch('.');
            for (int i = 1; i < d.len; ++i) {
                push_ch(d.digits[i]);
            }
        }
        append_exponent(push_ch, exp_ch, d.exp10);
    } else if (d.exp10 >= 0) {
        const int int_digits = d.exp10 + 1;
        int idx = 0;
        for (int i = 0; i < int_digits; ++i) {
            push_ch((idx < d.len) ? d.digits[idx++] : '0');
        }
        if (idx < d.len) {
            push_ch('.');
            while (idx < d.len) {
                push_ch(d.digits[idx++]);
            }
        }
    } else {
        push_ch('0');
        push_ch('.');
        for (int i = 0; i < (-d.exp10) - 1; ++i) {
            push_ch('0');
        }
        for (int i = 0; i < d.len; ++i) {
            push_ch(d.digits[i]);
        }
    }
    return out_len;
}

int format_double_body(double val, char verb, int prec_arg, bool shortest, bool alt_form,
                       bool plus_sign, bool space_sign,
                       char* sign_out, int& sign_len,
                       char* out, int out_cap) {
    uint64_t bits = 0;
    baf_rt_memcpy(&bits, &val, sizeof(bits));
    const bool neg = (bits >> 63) != 0;
    const uint64_t exp_bits = (bits >> 52) & 0x7FFULL;
    const uint64_t frac_bits = bits & ((1ULL << 52) - 1ULL);

    sign_len = 0;
    if (neg) {
        sign_out[sign_len++] = '-';
    } else if (plus_sign) {
        sign_out[sign_len++] = '+';
    } else if (space_sign) {
        sign_out[sign_len++] = ' ';
    }

    int out_len = 0;
    auto push_ch = [&](char ch) {
        if (out_len < out_cap) {
            out[out_len++] = ch;
        }
    };

    if (exp_bits == 0x7FFULL) {
        const char* word = (frac_bits != 0) ? "nan" : "inf";
        for (int i = 0; i < 3; ++i) push_ch(word[i]);
        return out_len;
    }

    const bool is_zero = (exp_bits == 0 && frac_bits == 0);
    if (shortest) {
        return format_shortest_body(exp_bits, frac_bits, is_zero, verb, out, out_cap);
    }
    ExactDecimal x;
    exact_decimal(exp_bits, frac_bits, x);
    // Digit at decimal position pos, counted from the most significant, or '0' past either end.
    const auto digit = [&](int pos) { return pos >= 0 && pos < x.n ? x.d[pos] : '0'; };
    const char exp_ch = (verb == 'E' || verb == 'G') ? 'E' : 'e';

    if (verb == 'f' || verb == 'F') {
        const int prec = (prec_arg < 0) ? 6 : prec_arg;
        round_decimal(x, x.dp + prec);
        if (x.n == 0 || x.dp <= 0) {
            push_ch('0');
        } else {
            for (int i = 0; i < x.dp; ++i) {
                push_ch(digit(i));
            }
        }
        if (prec > 0 || alt_form) {
            push_ch('.');
            for (int i = 0; i < prec; ++i) {
                push_ch(x.n == 0 ? '0' : digit(x.dp + i));
            }
        }
    } else if (verb == 'e' || verb == 'E') {
        const int prec = (prec_arg < 0) ? 6 : prec_arg;
        round_decimal(x, prec + 1);
        push_ch(x.n == 0 ? '0' : digit(0));
        if (prec > 0 || alt_form) {
            push_ch('.');
            for (int i = 1; i <= prec; ++i) {
                push_ch(digit(i));
            }
        }
        append_exponent(push_ch, exp_ch, x.n == 0 ? 0 : x.dp - 1);
    } else {
        // '%g': prec significant digits, in %e form for very small or large exponents.
        int prec = (prec_arg < 0) ? 6 : prec_arg;
        if (prec == 0) prec = 1;
        round_decimal(x, prec);
        const int exp10 = x.n == 0 ? 0 : x.dp - 1;
        // Without '#', trailing zeros go, and the point with them.
        const int shown = alt_form ? prec : (x.n > 0 ? x.n : 1);
        if (exp10 < -4 || exp10 >= prec) {
            push_ch(digit(0));
            if (shown > 1 || alt_form) {
                push_ch('.');
                for (int i = 1; i < shown; ++i) {
                    push_ch(digit(i));
                }
            }
            append_exponent(push_ch, exp_ch, exp10);
        } else {
            const int dp = x.n == 0 ? 1 : x.dp;
            if (dp <= 0) {
                push_ch('0');
            } else {
                for (int i = 0; i < dp; ++i) {
                    push_ch(digit(i));
                }
            }
            // Fraction digits run from position dp to the last significant digit.
            const int frac = shown - dp;
            if (frac > 0 || alt_form) {
                push_ch('.');
                for (int i = 0; i < frac; ++i) {
                    push_ch(digit(dp + i));
                }
            }
        }
    }

    return out_len;
}

} // namespace

void format_double(FmtOutput& output, double val, char verb, FmtSpec spec) {
    if (spec.left_align) {
        spec.zero_pad = false;
    }

    char sign[2];
    int sign_len = 0;
    char out[512];
    const int out_len = format_double_body(
        val, verb, spec.prec, false, spec.alt_form, spec.plus_sign, spec.space_sign,
        sign, sign_len, out, static_cast<int>(sizeof(out)));

    uint64_t bits = 0;
    baf_rt_memcpy(&bits, &val, sizeof(bits));
    if (((bits >> 52) & 0x7FFULL) == 0x7FFULL) {
        spec.zero_pad = false;
    }

    emit_formatted_num(output, sign, sign_len, out, out_len, 0, spec);
}

} // namespace baf_format_detail

extern "C" int64_t baf_rt_format_f64(double val, uint8_t verb, int64_t prec, uint64_t dst_addr, int64_t dst_cap) {
    if (dst_addr == 0 || dst_cap <= 0) {
        return 0;
    }
    char sign[2];
    int sign_len = 0;
    char out[512];
    const bool shortest = (prec < 0);
    const int clamped_prec = shortest ? -1 : static_cast<int>(prec > 1000 ? 1000 : prec);
    int out_len = baf_format_detail::format_double_body(
        val, static_cast<char>(verb), clamped_prec, shortest, false, false, false,
        sign, sign_len, out, static_cast<int>(sizeof(out)));
    auto* dst = reinterpret_cast<char*>(dst_addr);
    int64_t pos = 0;
    for (int i = 0; i < sign_len && pos < dst_cap; ++i) {
        dst[pos++] = sign[i];
    }
    for (int i = 0; i < out_len && pos < dst_cap; ++i) {
        dst[pos++] = out[i];
    }
    return pos;
}
