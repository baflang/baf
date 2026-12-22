#pragma once

namespace baf_format_detail __attribute__((visibility("hidden"))) {

class FmtOutput;

struct FmtSpec {
    bool left_align = false;
    bool plus_sign = false;
    bool space_sign = false;
    bool alt_form = false;
    bool zero_pad = false;
    int width = -1;
    int prec = -1;
};

void emit_formatted_num(FmtOutput& output, const char* prefix, int prefix_len,
                        const char* body, int body_len,
                        int zero_fill_before_body,
                        const FmtSpec& spec);
void format_double(FmtOutput& output, double val, char verb, FmtSpec spec);

} // namespace baf_format_detail
