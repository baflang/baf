#include "format_float_tables.hpp"
#include "format_internal.hpp"
#include "baf_runtime.h"

#include <cstdint>

namespace baf_format_detail {

namespace {

void normalize_pos_double(double abs_v, int& exp10, double& mantissa) {
    static constexpr double kPow10Pos[] = {1e256, 1e128, 1e64, 1e32, 1e16, 1e8, 1e4, 1e2, 1e1};
    static constexpr double kPow10Neg[] = {1e-256, 1e-128, 1e-64, 1e-32, 1e-16, 1e-8, 1e-4, 1e-2, 1e-1};
    static constexpr int kPow10Exp[] = {256, 128, 64, 32, 16, 8, 4, 2, 1};

    exp10 = 0;
    if (abs_v >= 10.0) {
        for (int i = 0; i < 9; ++i) {
            if (abs_v >= kPow10Pos[i]) {
                abs_v *= kPow10Neg[i];
                exp10 += kPow10Exp[i];
            }
        }
        while (abs_v >= 10.0) {
            abs_v *= 0.1;
            ++exp10;
        }
    } else if (abs_v < 1.0) {
        for (int i = 0; i < 9; ++i) {
            if (abs_v < kPow10Neg[i]) {
                abs_v *= kPow10Pos[i];
                exp10 -= kPow10Exp[i];
            }
        }
        while (abs_v < 1.0) {
            abs_v *= 10.0;
            --exp10;
        }
    }
    mantissa = abs_v;
}

void extract_digits(double mantissa, char* out, int count) {
    double v = mantissa;
    for (int i = 0; i < count; ++i) {
        int d = static_cast<int>(v);
        if (d < 0) d = 0;
        if (d > 9) d = 9;
        out[i] = static_cast<char>('0' + d);
        v = (v - static_cast<double>(d)) * 10.0;
    }
}

bool round_digits(char* digs, int len, char guard) {
    if (guard < '5') {
        return false;
    }
    for (int i = len - 1; i >= 0; --i) {
        if (digs[i] < '9') {
            digs[i] = static_cast<char>(digs[i] + 1);
            return false;
        }
        digs[i] = '0';
    }
    return true;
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
    double abs_v = neg ? -val : val;
    int exp10 = 0;
    double mant = 0.0;
    if (!is_zero) {
        normalize_pos_double(abs_v, exp10, mant);
    }

    if (verb == 'f') {
        int prec = (prec_arg < 0) ? 6 : prec_arg;
        if (prec > 40) prec = 40;

        if (is_zero) {
            push_ch('0');
            if (prec > 0 || alt_form) {
                push_ch('.');
                for (int i = 0; i < prec; ++i) push_ch('0');
            }
        } else {
            const int total_sig = exp10 + 1 + prec;
            if (total_sig < 0) {
                push_ch('0');
                if (prec > 0 || alt_form) {
                    push_ch('.');
                    for (int i = 0; i < prec; ++i) push_ch('0');
                }
            } else if (total_sig == 0) {
                char d0 = '0';
                extract_digits(mant, &d0, 1);
                if (d0 >= '5') {
                    if (prec == 0) {
                        push_ch('1');
                        if (alt_form) push_ch('.');
                    } else {
                        push_ch('0');
                        push_ch('.');
                        for (int i = 0; i < prec - 1; ++i) push_ch('0');
                        push_ch('1');
                    }
                } else {
                    push_ch('0');
                    if (prec > 0 || alt_form) {
                        push_ch('.');
                        for (int i = 0; i < prec; ++i) push_ch('0');
                    }
                }
            } else {
                const int extract_len = (total_sig < 18) ? total_sig : 18;
                char raw[20];
                extract_digits(mant, raw, extract_len + 1);
                char digs[20];
                for (int i = 0; i < extract_len; ++i) {
                    digs[i] = raw[i];
                }
                char guard = (total_sig <= 18) ? raw[extract_len] : '0';
                int final_len = extract_len;
                if (round_digits(digs, extract_len, guard)) {
                    for (int i = extract_len; i > 0; --i) {
                        digs[i] = digs[i - 1];
                    }
                    digs[0] = '1';
                    ++final_len;
                    ++exp10;
                }

                if (exp10 >= 0) {
                    const int int_digits = exp10 + 1;
                    int pos = 0;
                    for (int i = 0; i < int_digits; ++i) {
                        push_ch((pos < final_len) ? digs[pos++] : '0');
                    }
                    if (prec > 0 || alt_form) {
                        push_ch('.');
                        for (int i = 0; i < prec; ++i) {
                            push_ch((pos < final_len) ? digs[pos++] : '0');
                        }
                    }
                } else {
                    push_ch('0');
                    if (prec > 0 || alt_form) {
                        push_ch('.');
                        int lead_zeros = (-exp10) - 1;
                        int written = 0;
                        for (int i = 0; i < lead_zeros && written < prec; ++i, ++written) {
                            push_ch('0');
                        }
                        int pos = 0;
                        while (written < prec) {
                            push_ch((pos < final_len) ? digs[pos++] : '0');
                            ++written;
                        }
                    }
                }
            }
        }
    } else if (verb == 'e') {
        int prec = (prec_arg < 0) ? 6 : prec_arg;
        if (prec > 17) prec = 17;
        const int sig = prec + 1;
        char raw[20];
        char digs[20];
        int dlen = sig;
        if (is_zero) {
            for (int i = 0; i < sig; ++i) digs[i] = '0';
            exp10 = 0;
        } else {
            extract_digits(mant, raw, sig + 1);
            for (int i = 0; i < sig; ++i) digs[i] = raw[i];
            if (round_digits(digs, sig, raw[sig])) {
                for (int i = sig; i > 0; --i) digs[i] = digs[i - 1];
                digs[0] = '1';
                ++exp10;
            }
        }
        push_ch(digs[0]);
        if (prec > 0 || alt_form) {
            push_ch('.');
            for (int i = 1; i < sig && i < dlen + 1; ++i) {
                push_ch(digs[i]);
            }
            for (int i = dlen; i < sig; ++i) {
                push_ch('0');
            }
        }
        append_exponent(push_ch, 'e', exp10);
    } else {
        // '%g'
        int prec = (prec_arg < 0) ? 6 : prec_arg;
        if (prec == 0) prec = 1;
        if (prec > 17) prec = 17;

        if (is_zero) {
            push_ch('0');
            if (alt_form && prec > 1) {
                push_ch('.');
                for (int i = 1; i < prec; ++i) push_ch('0');
            }
        } else {
            char raw[20];
            extract_digits(mant, raw, prec + 1);
            char digs[20];
            for (int i = 0; i < prec; ++i) {
                digs[i] = raw[i];
            }
            int dlen = prec;
            if (round_digits(digs, prec, raw[prec])) {
                for (int i = prec; i > 0; --i) {
                    digs[i] = digs[i - 1];
                }
                digs[0] = '1';
                ++dlen;
                ++exp10;
            }
            if (!alt_form) {
                while (dlen > 1 && digs[dlen - 1] == '0') {
                    --dlen;
                }
            } else if (dlen > prec) {
                dlen = prec;
            }

            if (exp10 < -4 || exp10 >= prec) {
                push_ch(digs[0]);
                if (dlen > 1 || alt_form) {
                    push_ch('.');
                    for (int i = 1; i < dlen; ++i) {
                        push_ch(digs[i]);
                    }
                }
                append_exponent(push_ch, 'e', exp10);
            } else if (exp10 >= 0) {
                const int int_digits = exp10 + 1;
                int pos = 0;
                for (int i = 0; i < int_digits; ++i) {
                    push_ch((pos < dlen) ? digs[pos++] : '0');
                }
                if (pos < dlen || alt_form) {
                    push_ch('.');
                    while (pos < dlen) {
                        push_ch(digs[pos++]);
                    }
                }
            } else {
                push_ch('0');
                push_ch('.');
                for (int i = 0; i < (-exp10) - 1; ++i) {
                    push_ch('0');
                }
                for (int i = 0; i < dlen; ++i) {
                    push_ch(digs[i]);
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
