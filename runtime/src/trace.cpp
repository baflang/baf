// Panic stack traces.
//
// The trace walks the chain of frame pointers (every Baf function and the
// runtime keep one) and names each return address from the program's own
// DWARF, read from /proc/self/exe: .debug_info for the functions, including
// inlined ones, and .debug_line for the lines. The compiler emits DWARF 4 with
// one compile unit per package (codegen/llvm_debug_info.cpp): its name is the
// import path of a file and its compilation directory is the package's real
// directory, which is how a line's directory maps back to an import path.
//
// Nothing here allocates from the heap: it may run on a signal stack after a
// stack overflow, or with the collector in any state.

#include "baf_runtime.h"
#include "sys_internal.hpp"
#include "trace_internal.hpp"

#include <cstddef>
#include <cstdint>
#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>

extern "C" {
// The ELF header, as mapped; lld defines it.
extern const char __ehdr_start[] __attribute__((weak, visibility("hidden")));
#if defined(__x86_64__)
// The bounds of __morestack (tasks.cpp). Declared here, outside the unnamed
// namespace: GCC gives an extern "C" variable declared inside it internal
// linkage, so the reference would not resolve.
void __morestack();
extern char baf_morestack_end[];
#endif
}

namespace {

using baf_sys_detail::syscall;

// ---- Output

void write_bytes(const char* data, uint64_t len) {
    if (data != nullptr && len > 0) (void)baf_sys_write(2, data, static_cast<int64_t>(len));
}

uint64_t cstr_len(const char* s) {
    uint64_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

void write_cstr(const char* s) { write_bytes(s, cstr_len(s)); }

void write_uint(uint64_t n) {
    char buf[24];
    int pos = sizeof(buf);
    do {
        buf[--pos] = static_cast<char>('0' + n % 10);
        n /= 10;
    } while (n > 0);
    write_bytes(buf + pos, sizeof(buf) - pos);
}

bool bytes_equal(const char* a, uint64_t a_len, const char* b, uint64_t b_len) {
    if (a_len != b_len) return false;
    for (uint64_t i = 0; i < a_len; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

// ---- Reading DWARF

struct Span {
    const uint8_t* data = nullptr;
    uint64_t size = 0;
};

// Reads little-endian values; past the end it returns zeros and stays there.
struct Reader {
    const uint8_t* p;
    const uint8_t* end;

    bool done() const { return p >= end; }
    bool has(uint64_t n) const { return static_cast<uint64_t>(end - p) >= n; }
    void skip(uint64_t n) { p = has(n) ? p + n : end; }
    uint64_t fixed(unsigned n) {
        if (!has(n)) {
            p = end;
            return 0;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
        p += n;
        return v;
    }
    uint8_t u8() { return static_cast<uint8_t>(fixed(1)); }
    uint16_t u16() { return static_cast<uint16_t>(fixed(2)); }
    uint32_t u32() { return static_cast<uint32_t>(fixed(4)); }
    uint64_t u64() { return fixed(8); }
    uint64_t uleb() {
        uint64_t v = 0;
        unsigned shift = 0;
        while (p < end) {
            const uint8_t b = *p++;
            if (shift < 64) v |= static_cast<uint64_t>(b & 0x7f) << shift;
            shift += 7;
            if ((b & 0x80) == 0) break;
        }
        return v;
    }
    int64_t sleb() {
        int64_t v = 0;
        unsigned shift = 0;
        uint8_t b = 0;
        while (p < end) {
            b = *p++;
            if (shift < 64) v |= static_cast<int64_t>(b & 0x7f) << shift;
            shift += 7;
            if ((b & 0x80) == 0) break;
        }
        if (shift < 64 && (b & 0x40) != 0) v |= -(int64_t{1} << shift);
        return v;
    }
    const char* cstr() {
        const char* s = reinterpret_cast<const char*>(p);
        while (p < end && *p != 0) ++p;
        if (p < end) {
            ++p;
            return s;
        }
        return "";
    }
};

struct Debug {
    bool loaded = false;
    bool usable = false;
    const char* unavailable = "the program file cannot be read"; // why, when not usable
    uintptr_t bias = 0; // run-time address minus link-time address
    Span info, abbrev, line, str, ranges;
};

Debug debug;

// DWARF constants (DWARF 4, plus the DWARF 5 forms, so that any unit can be skipped).
constexpr uint64_t kTagCompileUnit = 0x11;
constexpr uint64_t kTagSubprogram = 0x2e;
constexpr uint64_t kTagInlinedSubroutine = 0x1d;
constexpr uint64_t kAtName = 0x03;
constexpr uint64_t kAtStmtList = 0x10;
constexpr uint64_t kAtLowPc = 0x11;
constexpr uint64_t kAtHighPc = 0x12;
constexpr uint64_t kAtCompDir = 0x1b;
constexpr uint64_t kAtAbstractOrigin = 0x31;
constexpr uint64_t kAtSpecification = 0x47;
constexpr uint64_t kAtRanges = 0x55;
constexpr uint64_t kAtCallColumn = 0x57;
constexpr uint64_t kAtCallFile = 0x58;
constexpr uint64_t kAtCallLine = 0x59;

struct Unit {
    uint64_t offset = 0;      // of the unit header in .debug_info
    uint64_t end = 0;         // end of the unit in .debug_info
    uint64_t die_offset = 0;  // of the first entry
    uint64_t abbrev_offset = 0;
    uint16_t version = 0;
    uint8_t addr_size = 8;
};

bool read_unit_header(uint64_t offset, Unit& unit) {
    Reader r{debug.info.data + offset, debug.info.data + debug.info.size};
    const uint32_t length = r.u32();
    if (length == 0 || length >= 0xfffffff0u || !r.has(length)) return false; // no 64-bit DWARF
    unit.offset = offset;
    unit.end = offset + 4 + length;
    unit.version = r.u16();
    if (unit.version < 2 || unit.version > 5) return false;
    if (unit.version >= 5) {
        (void)r.u8(); // unit type
        unit.addr_size = r.u8();
        unit.abbrev_offset = r.u32();
    } else {
        unit.abbrev_offset = r.u32();
        unit.addr_size = r.u8();
    }
    unit.die_offset = static_cast<uint64_t>(r.p - debug.info.data);
    return true;
}

// Looks up abbreviation codes, with an index for the small sequential codes LLVM assigns.
struct AbbrevTable {
    static constexpr uint64_t kIndexed = 1024;
    // Zero-initialized, so the tables take no space in the binary.
    bool indexed;
    uint64_t offset;
    const uint8_t* entries[kIndexed];

    // The entry for code: its tag, then the children flag and attribute specs.
    const uint8_t* find(uint64_t abbrev_offset, uint64_t code) {
        if (!indexed || abbrev_offset != offset) {
            indexed = true;
            offset = abbrev_offset;
            for (auto& e : entries) e = nullptr;
            Reader r{debug.abbrev.data + abbrev_offset, debug.abbrev.data + debug.abbrev.size};
            while (!r.done()) {
                const uint64_t c = r.uleb();
                if (c == 0) break;
                if (c < kIndexed) entries[c] = r.p;
                (void)r.uleb(); // tag
                (void)r.u8();   // children
                for (;;) {
                    const uint64_t attr = r.uleb();
                    const uint64_t form = r.uleb();
                    if (form == 0x21) (void)r.sleb(); // implicit_const
                    if ((attr == 0 && form == 0) || r.done()) break;
                }
            }
        }
        if (code < kIndexed) return entries[code];
        Reader r{debug.abbrev.data + abbrev_offset, debug.abbrev.data + debug.abbrev.size};
        while (!r.done()) {
            const uint64_t c = r.uleb();
            if (c == 0) return nullptr;
            if (c == code) return r.p;
            (void)r.uleb();
            (void)r.u8();
            for (;;) {
                const uint64_t attr = r.uleb();
                const uint64_t form = r.uleb();
                if (form == 0x21) (void)r.sleb();
                if ((attr == 0 && form == 0) || r.done()) break;
            }
        }
        return nullptr;
    }
};

// Two tables: the unit being searched, and one for references into other units.
AbbrevTable abbrevs[2];

struct AttrValue {
    uint64_t form = 0;
    uint64_t u = 0;
    const char* str = nullptr;
};

// Reads one attribute value of the given form. Returns false for a form it cannot size.
bool read_form(Reader& r, uint64_t form, const Unit& unit, AttrValue& v, int64_t implicit) {
    v.form = form;
    v.u = 0;
    v.str = nullptr;
    switch (form) {
    case 0x01: v.u = r.fixed(unit.addr_size); return true;            // addr
    case 0x03: r.skip(r.u16()); return true;                         // block2
    case 0x04: r.skip(r.u32()); return true;                         // block4
    case 0x05: v.u = r.u16(); return true;                           // data2
    case 0x06: v.u = r.u32(); return true;                           // data4
    case 0x07: v.u = r.u64(); return true;                           // data8
    case 0x08: v.str = r.cstr(); return true;                        // string
    case 0x09: r.skip(r.uleb()); return true;                        // block
    case 0x0a: r.skip(r.u8()); return true;                          // block1
    case 0x0b: v.u = r.u8(); return true;                            // data1
    case 0x0c: v.u = r.u8(); return true;                            // flag
    case 0x0d: v.u = static_cast<uint64_t>(r.sleb()); return true;   // sdata
    case 0x0e: {                                                     // strp
        const uint64_t off = r.u32();
        v.str = off < debug.str.size ? reinterpret_cast<const char*>(debug.str.data + off) : "";
        return true;
    }
    case 0x0f: v.u = r.uleb(); return true;                          // udata
    case 0x10: v.u = unit.version <= 2 ? r.fixed(unit.addr_size) : r.u32(); return true; // ref_addr
    case 0x11: v.u = unit.offset + r.u8(); return true;              // ref1
    case 0x12: v.u = unit.offset + r.u16(); return true;             // ref2
    case 0x13: v.u = unit.offset + r.u32(); return true;             // ref4
    case 0x14: v.u = unit.offset + r.u64(); return true;             // ref8
    case 0x15: v.u = unit.offset + r.uleb(); return true;            // ref_udata
    case 0x16: return read_form(r, r.uleb(), unit, v, implicit);     // indirect
    case 0x17: v.u = r.u32(); return true;                           // sec_offset
    case 0x18: r.skip(r.uleb()); return true;                        // exprloc
    case 0x19: v.u = 1; return true;                                 // flag_present
    case 0x20: r.skip(8); return true;                               // ref_sig8
    // DWARF 5, skipped: the values point into sections this reader does not use.
    case 0x1a: case 0x1b: case 0x22: case 0x23: (void)r.uleb(); return true;
    case 0x1c: case 0x1d: case 0x1f: r.skip(4); return true;
    case 0x1e: r.skip(16); return true;
    case 0x21: v.u = static_cast<uint64_t>(implicit); return true;
    case 0x24: r.skip(8); return true;
    case 0x25: case 0x29: r.skip(1); return true;
    case 0x26: case 0x2a: r.skip(2); return true;
    case 0x27: case 0x2b: r.skip(3); return true;
    case 0x28: case 0x2c: r.skip(4); return true;
    default: return false;
    }
}

// The attributes of one entry that the trace needs.
struct Entry {
    uint64_t offset = 0;
    uint64_t tag = 0;
    bool has_children = false;
    const char* name = nullptr;
    const char* comp_dir = nullptr;
    uint64_t stmt_list = ~uint64_t(0);
    uint64_t low_pc = 0;
    bool has_low = false;
    uint64_t high = 0;
    bool high_is_offset = false;
    bool has_high = false;
    uint64_t ranges = ~uint64_t(0);
    uint64_t origin = ~uint64_t(0); // abstract_origin or specification
    uint64_t call_file = 0;
    uint64_t call_line = 0;
    uint64_t call_column = 0;
};

// Reads the entry at r. Returns false at the end of a sibling list (a null
// entry, with e.tag 0) or on malformed data (with r at the end).
bool read_entry(Reader& r, const Unit& unit, AbbrevTable& table, Entry& e) {
    e = Entry{};
    e.offset = static_cast<uint64_t>(r.p - debug.info.data);
    const uint64_t code = r.uleb();
    if (code == 0) return false;
    const uint8_t* spec = table.find(unit.abbrev_offset, code);
    if (spec == nullptr) {
        r.p = r.end;
        return false;
    }
    Reader a{spec, debug.abbrev.data + debug.abbrev.size};
    e.tag = a.uleb();
    e.has_children = a.u8() != 0;
    for (;;) {
        const uint64_t attr = a.uleb();
        const uint64_t form = a.uleb();
        const int64_t implicit = form == 0x21 ? a.sleb() : 0;
        if (attr == 0 && form == 0) break;
        AttrValue v;
        if (!read_form(r, form, unit, v, implicit) || a.done()) {
            r.p = r.end;
            return false;
        }
        switch (attr) {
        case kAtName: e.name = v.str; break;
        case kAtCompDir: e.comp_dir = v.str; break;
        case kAtStmtList: e.stmt_list = v.u; break;
        case kAtLowPc: e.low_pc = v.u; e.has_low = true; break;
        case kAtHighPc:
            e.high = v.u;
            e.has_high = true;
            e.high_is_offset = form != 0x01;
            break;
        case kAtRanges: e.ranges = v.u; break;
        case kAtAbstractOrigin:
        case kAtSpecification: e.origin = v.u; break;
        case kAtCallFile: e.call_file = v.u; break;
        case kAtCallLine: e.call_line = v.u; break;
        case kAtCallColumn: e.call_column = v.u; break;
        default: break;
        }
    }
    return true;
}

// Whether the entry's code covers pc, a link-time address.
bool covers(const Entry& e, const Unit& unit, uint64_t unit_base, uint64_t pc) {
    if (e.has_low && e.has_high) {
        const uint64_t high = e.high_is_offset ? e.low_pc + e.high : e.high;
        return e.low_pc != 0 && pc >= e.low_pc && pc < high;
    }
    if (e.ranges == ~uint64_t(0) || e.ranges >= debug.ranges.size) return false;
    Reader r{debug.ranges.data + e.ranges, debug.ranges.data + debug.ranges.size};
    const uint64_t max = unit.addr_size == 4 ? 0xffffffffu : ~uint64_t(0);
    uint64_t base = unit_base;
    while (!r.done()) {
        const uint64_t begin = r.fixed(unit.addr_size);
        const uint64_t end = r.fixed(unit.addr_size);
        if (begin == 0 && end == 0) break;
        if (begin == max) {
            base = end;
            continue;
        }
        // lld writes discarded ranges as 1..1 or 0..size; neither holds real code.
        if (base + begin != 0 && pc >= base + begin && pc < base + end) return true;
    }
    return false;
}

// Finds the unit holding the entry at offset, for references into other units.
bool unit_of(uint64_t offset, Unit& unit) {
    uint64_t at = 0;
    while (at < debug.info.size) {
        if (!read_unit_header(at, unit)) return false;
        if (offset >= unit.die_offset && offset < unit.end) return true;
        at = unit.end;
    }
    return false;
}

// The name of a function entry, following abstract_origin and specification.
const char* function_name(const Entry& start) {
    Entry e = start;
    for (int hops = 0; hops < 8; ++hops) {
        if (e.name != nullptr) return e.name;
        if (e.origin == ~uint64_t(0) || e.origin >= debug.info.size) return nullptr;
        Unit unit;
        if (!unit_of(e.origin, unit)) return nullptr;
        Reader r{debug.info.data + e.origin, debug.info.data + unit.end};
        if (!read_entry(r, unit, abbrevs[1], e)) return nullptr;
    }
    return nullptr;
}

// ---- Line tables

struct LineHeader {
    const uint8_t* program = nullptr;
    const uint8_t* end = nullptr;
    const uint8_t* dirs = nullptr;
    const uint8_t* files = nullptr;
    uint8_t min_inst = 1;
    uint8_t max_ops = 1;
    bool default_is_stmt = true;
    int8_t line_base = 0;
    uint8_t line_range = 1;
    uint8_t opcode_base = 1;
    const uint8_t* opcode_lengths = nullptr;
};

bool read_line_header(uint64_t offset, LineHeader& h) {
    if (offset >= debug.line.size) return false;
    Reader r{debug.line.data + offset, debug.line.data + debug.line.size};
    const uint32_t length = r.u32();
    if (length >= 0xfffffff0u || !r.has(length)) return false;
    h.end = r.p + length;
    const uint16_t version = r.u16();
    if (version < 2 || version > 4) return false;
    const uint32_t header_length = r.u32();
    h.program = r.p + header_length;
    h.min_inst = r.u8();
    if (version >= 4) h.max_ops = r.u8();
    h.default_is_stmt = r.u8() != 0;
    h.line_base = static_cast<int8_t>(r.u8());
    h.line_range = r.u8();
    h.opcode_base = r.u8();
    h.opcode_lengths = r.p;
    r.skip(h.opcode_base > 0 ? h.opcode_base - 1 : 0);
    h.dirs = r.p;
    while (!r.done() && *r.p != 0) (void)r.cstr();
    r.skip(1);
    h.files = r.p;
    return h.line_range != 0 && h.program <= h.end;
}

struct FileName {
    const char* dir = nullptr; // null for the compilation directory
    const char* name = nullptr;
};

FileName line_file(const LineHeader& h, uint64_t index) {
    Reader r{h.files, h.program};
    for (uint64_t i = 1; !r.done() && *r.p != 0; ++i) {
        const char* name = r.cstr();
        const uint64_t dir = r.uleb();
        (void)r.uleb();
        (void)r.uleb();
        if (i != index) continue;
        FileName f;
        f.name = name;
        if (dir > 0) {
            Reader d{h.dirs, h.files};
            for (uint64_t j = 1; !d.done() && *d.p != 0; ++j) {
                const char* s = d.cstr();
                if (j == dir) f.dir = s;
            }
        }
        return f;
    }
    return FileName{};
}

struct Row {
    uint64_t file = 0;
    uint64_t line = 0;
    uint64_t column = 0;
};

// Runs the line program at offset and finds the row that covers pc.
bool find_row(const LineHeader& h, uint64_t pc, Row& out) {
    Reader r{h.program, h.end};
    struct State {
        uint64_t address = 0;
        uint64_t file = 1;
        uint64_t line = 1;
        uint64_t column = 0;
    };
    State s;
    State prev;
    bool have_prev = false;
    const auto emit = [&](bool end_sequence) {
        if (have_prev && prev.address <= pc && pc < s.address && prev.address != 0) {
            out = Row{prev.file, prev.line, prev.column};
            return true;
        }
        prev = s;
        have_prev = !end_sequence;
        return false;
    };
    while (!r.done()) {
        const uint8_t op = r.u8();
        if (op >= h.opcode_base) {
            const uint8_t adjusted = static_cast<uint8_t>(op - h.opcode_base);
            s.address += static_cast<uint64_t>(adjusted / h.line_range) * h.min_inst;
            s.line += static_cast<int64_t>(h.line_base) + adjusted % h.line_range;
            if (emit(false)) return true;
            continue;
        }
        switch (op) {
        case 0: { // extended
            const uint64_t len = r.uleb();
            const uint8_t* next = r.has(len) ? r.p + len : r.end;
            const uint8_t sub = len > 0 ? r.u8() : 0;
            if (sub == 1) { // end_sequence
                if (emit(true)) return true;
                s = State{};
            } else if (sub == 2) { // set_address
                s.address = r.fixed(static_cast<unsigned>(len - 1 <= 8 ? len - 1 : 8));
            }
            r.p = next;
            break;
        }
        case 1: if (emit(false)) return true; break;                                      // copy
        case 2: s.address += r.uleb() * h.min_inst; break;                                // advance_pc
        case 3: s.line += static_cast<uint64_t>(r.sleb()); break;                         // advance_line
        case 4: s.file = r.uleb(); break;                                                 // set_file
        case 5: s.column = r.uleb(); break;                                               // set_column
        case 6: case 7: case 10: case 11: break;                                          // flags
        case 8: s.address += static_cast<uint64_t>((255 - h.opcode_base) / h.line_range) * h.min_inst; break;
        case 9: s.address += r.u16(); break;                                              // fixed_advance_pc
        default:
            for (uint8_t i = 0; i < h.opcode_lengths[op - 1]; ++i) (void)r.uleb();
            break;
        }
    }
    return false;
}

// ---- Paths

// The import path directory of a package directory, from the compile units:
// "net/http" for the unit named "net/http/server.baf" whose directory is dir.
bool import_dir(const char* dir, const char*& out, uint64_t& out_len) {
    const uint64_t dir_len = cstr_len(dir);
    uint64_t at = 0;
    Unit unit;
    while (at < debug.info.size && read_unit_header(at, unit)) {
        Reader r{debug.info.data + unit.die_offset, debug.info.data + unit.end};
        Entry e;
        if (read_entry(r, unit, abbrevs[1], e) && e.tag == kTagCompileUnit && e.comp_dir != nullptr &&
            e.name != nullptr && bytes_equal(e.comp_dir, cstr_len(e.comp_dir), dir, dir_len)) {
            uint64_t len = cstr_len(e.name);
            while (len > 0 && e.name[len - 1] != '/') --len;
            out = e.name;
            out_len = len > 0 ? len - 1 : 0;
            return true;
        }
        at = unit.end;
    }
    return false;
}

// ---- Frames

struct Frame {
    const char* dir = nullptr; // the import directory, or the real one if unknown
    uint64_t dir_len = 0;
    const char* file = nullptr;
    uint64_t line = 0;
    uint64_t column = 0;
    const char* function = nullptr;
    bool runtime = false; // in std/runtime, which the trace leaves out
};

void set_file(Frame& f, const LineHeader& h, uint64_t index, const char* comp_dir) {
    const FileName name = line_file(h, index);
    f.file = name.name;
    const char* dir = name.dir != nullptr ? name.dir : comp_dir;
    if (dir == nullptr) return;
    if (!import_dir(dir, f.dir, f.dir_len)) {
        f.dir = dir;
        f.dir_len = cstr_len(dir);
    }
    f.runtime = bytes_equal(f.dir, f.dir_len, "runtime", 7);
}

// Names the code at pc (a link-time address): the innermost inlined call
// first. Returns how many frames it wrote, at most max.
int symbolize(uint64_t pc, Frame* out, int max) {
    uint64_t at = 0;
    Unit unit;
    while (at < debug.info.size && read_unit_header(at, unit)) {
        at = unit.end;
        Reader r{debug.info.data + unit.die_offset, debug.info.data + unit.end};
        Entry cu;
        if (!read_entry(r, unit, abbrevs[0], cu) || cu.tag != kTagCompileUnit) continue;
        if (!covers(cu, unit, cu.low_pc, pc)) continue;

        // The functions and inlined calls that contain pc, outermost first.
        constexpr int kMaxChain = 32;
        Entry chain[kMaxChain];
        int chain_len = 0;
        int chain_depth = -1;
        int depth = 1;
        Entry e;
        while (!r.done() && depth > 0) {
            if (!read_entry(r, unit, abbrevs[0], e)) {
                if (e.tag == 0 && !r.done()) --depth;
                continue;
            }
            if ((e.tag == kTagSubprogram || e.tag == kTagInlinedSubroutine) && depth > chain_depth &&
                chain_len < kMaxChain && covers(e, unit, cu.low_pc, pc)) {
                chain[chain_len++] = e;
                chain_depth = depth;
            }
            if (e.has_children) ++depth;
        }

        LineHeader header;
        if (cu.stmt_list == ~uint64_t(0) || !read_line_header(cu.stmt_list, header)) return 0;
        Row row;
        if (!find_row(header, pc, row)) return 0;
        int n = 0;
        Frame f;
        set_file(f, header, row.file, cu.comp_dir);
        f.line = row.line;
        f.column = row.column;
        for (int i = chain_len - 1; i >= 0 && n < max; --i) {
            f.function = function_name(chain[i]);
            out[n++] = f;
            // The next frame out is where this inlined call was made.
            f = Frame{};
            set_file(f, header, chain[i].call_file, cu.comp_dir);
            f.line = chain[i].call_line;
            f.column = chain[i].call_column;
        }
        if (chain_len == 0 && n < max) out[n++] = f;
        return n;
    }
    return 0;
}

// Maps the program's own file and finds its debug sections.
void load_debug() {
    if (debug.loaded) return;
    debug.loaded = true;
    const int64_t fd = syscall(SYS_openat, static_cast<uint64_t>(AT_FDCWD),
                               reinterpret_cast<uint64_t>("/proc/self/exe"), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    const int64_t size = syscall(SYS_lseek, static_cast<uint64_t>(fd), 0, 2 /* SEEK_END */);
    int64_t addr = -1;
    if (size > static_cast<int64_t>(sizeof(Elf64_Ehdr))) {
        addr = syscall(SYS_mmap, 0, static_cast<uint64_t>(size), PROT_READ, MAP_PRIVATE,
                       static_cast<uint64_t>(fd), 0);
    }
    (void)syscall(SYS_close, static_cast<uint64_t>(fd));
    if (addr < 0) return; // an error, or the file was too small
    debug.unavailable = "the program file is not a readable ELF file";
    const auto* file = reinterpret_cast<const uint8_t*>(addr);
    const uint64_t file_size = static_cast<uint64_t>(size);
    const auto* ehdr = reinterpret_cast<const Elf64_Ehdr*>(file);
    if (ehdr->e_ident[EI_MAG0] != ELFMAG0 || ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
        ehdr->e_ident[EI_CLASS] != ELFCLASS64 || ehdr->e_shentsize != sizeof(Elf64_Shdr) ||
        ehdr->e_shoff + uint64_t{ehdr->e_shnum} * sizeof(Elf64_Shdr) > file_size ||
        ehdr->e_shstrndx >= ehdr->e_shnum) {
        return;
    }
    // The load bias: where the ELF header is mapped, minus its link-time address.
    if (__ehdr_start != nullptr && ehdr->e_phoff + uint64_t{ehdr->e_phnum} * sizeof(Elf64_Phdr) <= file_size) {
        const auto* phdrs = reinterpret_cast<const Elf64_Phdr*>(file + ehdr->e_phoff);
        for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
            if (phdrs[i].p_type == PT_LOAD && phdrs[i].p_offset == 0) {
                debug.bias = reinterpret_cast<uintptr_t>(__ehdr_start) - phdrs[i].p_vaddr;
                break;
            }
        }
    }
    const auto* shdrs = reinterpret_cast<const Elf64_Shdr*>(file + ehdr->e_shoff);
    const Elf64_Shdr& names = shdrs[ehdr->e_shstrndx];
    for (uint16_t i = 0; i < ehdr->e_shnum; ++i) {
        const Elf64_Shdr& sh = shdrs[i];
        if (sh.sh_type != SHT_PROGBITS || sh.sh_offset + sh.sh_size > file_size ||
            sh.sh_name >= names.sh_size) {
            continue;
        }
        const char* name = reinterpret_cast<const char*>(file + names.sh_offset + sh.sh_name);
        const Span span{file + sh.sh_offset, sh.sh_size};
        const uint64_t len = cstr_len(name);
        if (bytes_equal(name, len, ".debug_info", 11)) debug.info = span;
        else if (bytes_equal(name, len, ".debug_abbrev", 13)) debug.abbrev = span;
        else if (bytes_equal(name, len, ".debug_line", 11)) debug.line = span;
        else if (bytes_equal(name, len, ".debug_str", 10)) debug.str = span;
        else if (bytes_equal(name, len, ".debug_ranges", 13)) debug.ranges = span;
    }
    debug.usable = debug.info.size > 0 && debug.abbrev.size > 0 && debug.line.size > 0;
    debug.unavailable = "the program was built without debug info";
}

// ---- Walking the stack

// Steps from one frame record (saved frame pointer, return address) to the
// caller's. The records must move up the stack, by a sane amount.
#if defined(__x86_64__)
// Whether pc is in __morestack, whose frame record lies on the previous
// segment of a segmented task stack: anywhere relative to the frame above.
bool in_morestack(uintptr_t pc) {
    return pc >= reinterpret_cast<uintptr_t>(&__morestack) && pc < reinterpret_cast<uintptr_t>(baf_morestack_end);
}
#else
bool in_morestack(uintptr_t) {
    return false;
}
#endif

bool next_frame(uintptr_t& fp, uintptr_t& ret) {
    if (fp == 0 || (fp & 7) != 0) return false;
    const auto* record = reinterpret_cast<const uintptr_t*>(fp);
    const uintptr_t caller_fp = record[0];
    ret = record[1];
    if (ret == 0) return false;
    if (in_morestack(ret)) {
        fp = caller_fp;
        return true;
    }
    if (caller_fp != 0 && (caller_fp <= fp || caller_fp - fp > (uintptr_t{1} << 26))) {
        fp = 0; // report this return address, then stop
        return true;
    }
    fp = caller_fp;
    return true;
}

constexpr int kHeadFrames = 100; // return addresses shown from the top of a deep stack
constexpr int kTailFrames = 20;  // and from its bottom

struct Trace {
    // The first frame: the faulting instruction itself, rather than a return address.
    uintptr_t first_pc = 0;
    uintptr_t fp = 0;
};

// Calls visit(index, pc) for each code address on the stack, with return
// addresses moved back into their call instruction.
template <typename Visit>
uint64_t walk(const Trace& t, Visit visit) {
    uint64_t index = 0;
    if (t.first_pc != 0) visit(index++, t.first_pc);
    uintptr_t fp = t.fp;
    uintptr_t ret = 0;
    while (next_frame(fp, ret)) {
        if (!in_morestack(ret)) visit(index++, ret - 1);
    }
    return index;
}

// Whether f is the frame that loc names: in its file, at its line or in its
// function. A deferred call names its defer statement, though the function
// runs it on the way out.
bool same_place(const Frame& f, const BafLocation* loc) {
    if (loc == nullptr || f.file == nullptr) return false;
    const bool same_function = f.function != nullptr &&
                               bytes_equal(f.function, cstr_len(f.function), loc->function.data,
                                           static_cast<uint64_t>(loc->function.len));
    if (static_cast<int64_t>(f.line) != loc->line && !same_function) return false;
    // loc->file is "<import dir>/<file>" or just "<file>".
    const uint64_t file_len = cstr_len(f.file);
    const uint64_t want = f.dir_len > 0 ? f.dir_len + 1 + file_len : file_len;
    if (static_cast<uint64_t>(loc->file.len) != want) return false;
    if (f.dir_len > 0) {
        return bytes_equal(loc->file.data, f.dir_len, f.dir, f.dir_len) && loc->file.data[f.dir_len] == '/' &&
               bytes_equal(loc->file.data + f.dir_len + 1, file_len, f.file, file_len);
    }
    return bytes_equal(loc->file.data, file_len, f.file, file_len);
}

void print_frame(const Frame& f) {
    write_cstr("    at ");
    if (f.dir_len > 0) {
        write_bytes(f.dir, f.dir_len);
        write_cstr("/");
    }
    write_cstr(f.file != nullptr ? f.file : "?");
    if (f.line > 0) { // 0 is code with no line of its own
        write_cstr(":");
        write_uint(f.line);
    }
    if (f.line > 0 && f.column > 0) {
        write_cstr(":");
        write_uint(f.column);
    }
    if (f.function != nullptr) {
        write_cstr(" in ");
        write_cstr(f.function);
    }
    write_cstr("\n");
}

int32_t tracing = 0;

// The input a fuzz target is running on (baf_rt_set_fuzz_input), printed
// after the trace so that a panic in the target can be reproduced.
const uint8_t* fuzz_input = nullptr;
int64_t fuzz_input_len = -1;

void print_fuzz_input() {
    const int64_t n = __atomic_load_n(&fuzz_input_len, __ATOMIC_ACQUIRE);
    if (n < 0) return;
    write_cstr("    fuzz input (");
    write_uint(static_cast<uint64_t>(n));
    write_cstr(" bytes): ");
    static const char kHex[] = "0123456789abcdef";
    char buf[128];
    int pos = 0;
    for (int64_t i = 0; i < n; ++i) {
        buf[pos++] = kHex[fuzz_input[i] >> 4];
        buf[pos++] = kHex[fuzz_input[i] & 15];
        if (pos == sizeof(buf)) {
            write_bytes(buf, pos);
            pos = 0;
        }
    }
    buf[pos++] = '\n';
    write_bytes(buf, pos);
}

void print_stack(const Trace& t, const BafLocation* loc);

void print_trace(const Trace& t, const BafLocation* loc) {
    // One trace at a time; a second panicking thread waits for the first to exit.
    if (__atomic_exchange_n(&tracing, 1, __ATOMIC_ACQ_REL) != 0) {
        for (;;) {
            constexpr int64_t kSecond[2] = {1, 0};
            (void)syscall(SYS_nanosleep, reinterpret_cast<uint64_t>(kSecond), 0);
        }
    }
    print_stack(t, loc);
    print_fuzz_input();
}

void print_stack(const Trace& t, const BafLocation* loc) {
    load_debug();
    if (!debug.usable) {
        // Say so, so that a missing trace does not read as a stack of one frame.
        write_cstr("    (no stack trace: ");
        write_cstr(debug.unavailable);
        write_cstr(")\n");
        return;
    }
    const uint64_t total = walk(t, [](uint64_t, uintptr_t) {});

    // Frames up to and including the place the panic message already named
    // (the panicking function, or the caller of a tracked one) are left out.
    // So are frames without debug info and frames in std/runtime.
    bool skipping = loc != nullptr;
    if (skipping) {
        bool found = false;
        walk(t, [&](uint64_t index, uintptr_t pc) {
            if (found || index >= kHeadFrames) return;
            Frame frames[8];
            const int n = symbolize(pc - debug.bias, frames, 8);
            for (int i = 0; i < n; ++i) found = found || same_place(frames[i], loc);
        });
        skipping = found;
    }
    bool elided = false;
    walk(t, [&](uint64_t index, uintptr_t pc) {
        if (index >= kHeadFrames && index + kTailFrames < total) {
            if (!elided && !skipping) {
                elided = true;
                write_cstr("    ... ");
                write_uint(total - kHeadFrames - kTailFrames);
                write_cstr(" frames elided ...\n");
            }
            return;
        }
        Frame frames[8];
        const int n = symbolize(pc - debug.bias, frames, 8);
        for (int i = 0; i < n; ++i) {
            if (skipping) {
                skipping = !same_place(frames[i], loc);
                continue;
            }
            if (!frames[i].runtime) print_frame(frames[i]);
        }
    });
}

} // namespace

namespace baf_trace_detail {

void print_trace_from(uintptr_t pc, uintptr_t fp) {
    Trace t;
    t.first_pc = pc;
    t.fp = fp;
    print_trace(t, nullptr);
}

} // namespace baf_trace_detail

extern "C" {

void baf_rt_set_fuzz_input(const uint8_t* data, int64_t len) {
    fuzz_input = data;
    __atomic_store_n(&fuzz_input_len, len, __ATOMIC_RELEASE);
}

[[gnu::noinline]] void baf_rt_traceback(const BafLocation* loc) {
    Trace t;
    t.fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    print_trace(t, loc);
}

} // extern "C"
