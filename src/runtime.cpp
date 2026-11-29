#include "runtime.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <direct.h>
#include <intrin.h>
#include <sys/stat.h>
#include <windows.h>
#if defined(_MSC_VER)
#include <tmmintrin.h>
#include <wmmintrin.h>
#endif
#else
#include <cpuid.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

extern "C" {

// Running total of bytes written by the printing helpers. "print" in Jai
// returns the number of bytes it produced, so codegen resets this before the
// call and reads it afterwards.
static int64_t g_print_count = 0;

// "tprint" captures formatted output into a string instead of stdout.
static bool g_capture_active = false;
static std::string g_capture_buffer;
// "print(..., to_standard_error = true)" routes the next print to stderr.
static bool g_print_to_stderr = false;

static void __dai_write_bytes(const char* data, size_t len) {
    if (!data || len == 0) return;
    if (g_capture_active) {
        g_capture_buffer.append(data, len);
        return;
    }
    FILE* stream = g_print_to_stderr ? stderr : stdout;
    std::fwrite(data, 1, len, stream);
    std::fflush(stream);
    g_print_count += static_cast<int64_t>(len);
}

void __dai_print_reset() {
    g_print_count = 0;
}

int64_t __dai_print_total() {
    return g_print_count;
}

void __dai_print_bytes(const char* data, int64_t len) {
    if (!data || len <= 0) return;
    __dai_write_bytes(data, static_cast<size_t>(len));
}

// Selects where the printing helpers write; 0 restores stdout.
void __dai_print_stream(int64_t toStderr) {
    g_print_to_stderr = toStderr != 0;
}

void __dai_print_i64(int64_t value) {
    char buffer[32];
    int n = std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(value));
    if (n > 0) __dai_write_bytes(buffer, static_cast<size_t>(n));
}

void __dai_print_u64(uint64_t value) {
    char buffer[32];
    int n = std::snprintf(buffer, sizeof(buffer), "%llu",
                          static_cast<unsigned long long>(value));
    if (n > 0) __dai_write_bytes(buffer, static_cast<size_t>(n));
}

// Matches internal/basic/format-integer.jai "print_u64_base_n": the minus sign
// only appears for signed base-10 values, padding fills up to at least
// minimumDigits, and commas go between groups counted from the right.
void __dai_print_int_style(int64_t value, int64_t base, int64_t minimumDigits,
                           int32_t padding, int64_t digitsPerComma, int64_t commaCount,
                           const char* commaData, int32_t isSigned) {
    if (base < 2 || base > 64) base = 10;
    if (padding == 0) padding = '0';

    bool negative = false;
    uint64_t magnitude;
    if (isSigned && base == 10) {
        negative = value < 0;
        magnitude = negative ? static_cast<uint64_t>(0) - static_cast<uint64_t>(value)
                             : static_cast<uint64_t>(value);
    } else {
        magnitude = static_cast<uint64_t>(value);
    }

    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.";
    char text[64];
    int64_t count = 0;
    do {
        text[63 - count] = digits[magnitude % static_cast<uint64_t>(base)];
        magnitude /= static_cast<uint64_t>(base);
        ++count;
    } while (magnitude != 0);

    int64_t remaining = count;
    int64_t minimum = minimumDigits < 0 ? 0 : minimumDigits;
    if (minimum > 64) minimum = 64;
    if (minimum > remaining) remaining = minimum;

    std::string out;
    if (negative) out += '-';
    for (int64_t position = remaining - 1; position >= 0; --position) {
        if (position >= count) {
            out += static_cast<char>(padding);
        } else {
            out += text[63 - position];
        }
        if (position > 0 && digitsPerComma > 0 && position % digitsPerComma == 0 &&
            commaData && commaCount > 0) {
            out.append(commaData, static_cast<size_t>(commaCount));
        }
    }
    __dai_write_bytes(out.data(), out.size());
}

// The default "%" text of a float: six fractional digits with trailing zeros
// (and the point itself) removed, or the plain integer past 2^53 — the
// Basic module's FormatFloat default. Buffer needs room for the widest double.
static int dai_default_float_text(double value, char* buffer, size_t capacity) {
    if (std::isnan(value)) {
        std::snprintf(buffer, capacity, "NaN");
        return static_cast<int>(std::strlen(buffer));
    }
    if (std::isinf(value)) {
        std::snprintf(buffer, capacity, value < 0 ? "-Inf" : "Inf");
        return static_cast<int>(std::strlen(buffer));
    }
    if (std::fabs(value) >= 9007199254740992.0) {
        return std::snprintf(buffer, capacity, "%.0f", value);
    }
    int n = std::snprintf(buffer, capacity, "%.6f", value);
    if (n > 0) {
        char* dot = std::strchr(buffer, '.');
        if (dot) {
            char* end = buffer + n;
            while (end > dot + 1 && end[-1] == '0') --end;
            if (end == dot + 1) --end;
            *end = '\0';
            n = static_cast<int>(end - buffer);
        }
    }
    return n;
}

void __dai_print_f64(double value) {
    char buffer[400];
    int n = dai_default_float_text(value, buffer, sizeof(buffer));
    if (n > 0) __dai_write_bytes(buffer, static_cast<size_t>(n));
}

void __dai_print_bool(uint8_t value) {
    const char* text = value ? "true" : "false";
    __dai_write_bytes(text, std::strlen(text));
}

void __dai_print_str(int64_t count, const char* data) {
    if (!data || count <= 0) return;
    __dai_write_bytes(data, static_cast<size_t>(count));
}

// Matches internal/basic/format.jai "render_item" for a string inside an
// aggregate: quotes around it, and line feeds written as "\n".
void __dai_print_quoted_str(int64_t count, const char* data) {
    __dai_write_bytes("\"", 1);
    if (data && count > 0) {
        for (int64_t i = 0; i < count; ++i) {
            if (data[i] == '\n') {
                __dai_write_bytes("\\n", 2);
            } else {
                __dai_write_bytes(data + i, 1);
            }
        }
    }
    __dai_write_bytes("\"", 1);
}

void __dai_print_ptr(const void* value) {
    if (!value) {
        __dai_write_bytes("null", 4);
        return;
    }
    char buffer[32];
    int n = std::snprintf(buffer, sizeof(buffer), "%p", value);
    if (n > 0) __dai_write_bytes(buffer, static_cast<size_t>(n));
}

void __dai_print_char(uint8_t value) {
    char c = static_cast<char>(value);
    __dai_write_bytes(&c, 1);
}

// Mirrors the layout of the type descriptors emitted by Codegen. The tags match
// the prelude "Type_Info_Tag" enum.
static int64_t descriptorInt(const char* descriptor, size_t offset, size_t size) {
    int64_t value = 0;
    std::memcpy(&value, descriptor + offset, size);
    return value;
}

// Renders a type's name from its descriptor, following the prelude's
// "Type_Info_*" struct layouts.
void __dai_print_type_info(const void* descriptor) {
    const char* info = static_cast<const char*>(descriptor);
    if (!info) {
        __dai_print_str(7, "unknown");
        return;
    }
    int32_t tag = static_cast<int32_t>(descriptorInt(info, 0, 4));
    int64_t size = descriptorInt(info, 8, 8);
    auto printText = [](const std::string& text) {
        if (!text.empty()) __dai_print_str(static_cast<int64_t>(text.size()), text.data());
    };
    switch (tag) {
    case 0: { // INTEGER
        bool isSigned = descriptorInt(info, 16, 1) != 0;
        printText(std::string(isSigned ? "s" : "u") + std::to_string(size * 8));
        break;
    }
    case 1: // FLOAT
        printText("float" + std::to_string(size * 8));
        break;
    case 2: __dai_print_str(4, "bool"); break;
    case 3: __dai_print_str(6, "string"); break;
    case 4: { // POINTER
        const char* target = *reinterpret_cast<const char* const*>(info + 16);
        if (!target) {
            __dai_print_str(4, "null");
            break;
        }
        __dai_print_str(1, "*");
        __dai_print_type_info(target);
        break;
    }
    case 5: __dai_print_str(9, "procedure"); break;
    case 6: __dai_print_str(4, "void"); break;
    case 7: { // STRUCT: name { count @16, data @24 }
        int64_t count = descriptorInt(info, 16, 8);
        const char* text = *reinterpret_cast<const char* const*>(info + 24);
        if (text && count > 0) __dai_print_str(count, text);
        else __dai_print_str(18, "(anonymous struct)");
        break;
    }
    case 8: { // ARRAY: element_type @16, array_type @24, array_count @32
        const char* element = *reinterpret_cast<const char* const*>(info + 16);
        int64_t kind = descriptorInt(info, 24, 2);
        int64_t count = descriptorInt(info, 32, 8);
        __dai_print_str(1, "[");
        if (kind == 2) __dai_print_str(2, "..");
        else if (kind == 0) printText(std::to_string(count));
        __dai_print_str(2, "] ");
        __dai_print_type_info(element);
        break;
    }
    case 10: __dai_print_str(3, "Any"); break;
    case 11: { // ENUM: name { count @16, data @24 }
        int64_t count = descriptorInt(info, 16, 8);
        const char* text = *reinterpret_cast<const char* const*>(info + 24);
        if (text && count > 0) __dai_print_str(count, text);
        break;
    }
    case 13: __dai_print_str(4, "Type"); break;
    case 14: __dai_print_str(4, "Code"); break;
    default: __dai_print_str(7, "unknown"); break;
    }
}

// Matches internal/basic/format.jai "render_item": an Any with neither a
// descriptor nor storage prints as "Any.{}"; a partially null Any is a fault.
void __dai_format_fail(const char* message) {
    std::fprintf(stderr, "assertion failed: %s\n", message ? message : "");
    std::fflush(stderr);
    std::abort();
}

// Prints the value described by a runtime Type_Info descriptor. This is how
// "print_item_to_builder" renders a dynamically typed "Any".
void __dai_print_described_value(const void* descriptor, const void* data) {
    if (!descriptor) {
        if (!data) {
            __dai_print_str(6, "Any.{}");
            return;
        }
        __dai_format_fail("cannot format an Any without type metadata");
    }
    const char* info = static_cast<const char*>(descriptor);
    const char* value = static_cast<const char*>(data);
    int32_t tag = static_cast<int32_t>(descriptorInt(info, 0, 4));
    int64_t size = descriptorInt(info, 8, 8);
    bool isSigned = descriptorInt(info, 16, 1) != 0;
    if (!value && size > 0) {
        __dai_format_fail("cannot format an Any without payload storage");
    }

    switch (tag) {
    case 0: { // INTEGER
        int64_t number = 0;
        if (size == 1) {
            number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int8_t*>(value))
                              : static_cast<int64_t>(*reinterpret_cast<const uint8_t*>(value));
        } else if (size == 2) {
            number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int16_t*>(value))
                              : static_cast<int64_t>(*reinterpret_cast<const uint16_t*>(value));
        } else if (size == 4) {
            number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int32_t*>(value))
                              : static_cast<int64_t>(*reinterpret_cast<const uint32_t*>(value));
        } else {
            number = *reinterpret_cast<const int64_t*>(value);
        }
        if (isSigned) {
            __dai_print_i64(number);
        } else {
            __dai_print_u64(static_cast<uint64_t>(number));
        }
        break;
    }
    case 1: { // FLOAT
        double number = size == 4 ? static_cast<double>(*reinterpret_cast<const float*>(value))
                                  : *reinterpret_cast<const double*>(value);
        __dai_print_f64(number);
        break;
    }
    case 2: // BOOL
        __dai_print_bool(*reinterpret_cast<const uint8_t*>(value) != 0);
        break;
    case 3: { // STRING
        int64_t count = *reinterpret_cast<const int64_t*>(value);
        const char* text = *reinterpret_cast<const char* const*>(value + 8);
        __dai_print_str(count, text);
        break;
    }
    case 11: { // ENUM: print the name of the matching member
        int64_t number = 0;
        if (size == 1) {
            number = *reinterpret_cast<const uint8_t*>(value);
        } else if (size == 2) {
            number = *reinterpret_cast<const uint16_t*>(value);
        } else if (size == 4) {
            number = *reinterpret_cast<const uint32_t*>(value);
        } else {
            number = *reinterpret_cast<const int64_t*>(value);
        }
        int64_t nameCount = descriptorInt(info, 40, 8);
        const char* names = *reinterpret_cast<const char* const*>(info + 48);
        int64_t valueCount = descriptorInt(info, 56, 8);
        const char* values = *reinterpret_cast<const char* const*>(info + 64);
        // "enum_flags" values print as the names of the members they combine.
        if ((descriptorInt(info, 74, 2) & 1) != 0) {
            int64_t remaining = number;
            bool first = true;
            for (int64_t i = 0; i < nameCount && i < valueCount; ++i) {
                int64_t memberValue = *reinterpret_cast<const int64_t*>(values + i * 8);
                if (memberValue == 0) continue;
                if ((remaining & memberValue) != memberValue) continue;
                if (!first) __dai_print_str(3, " | ");
                int64_t count = *reinterpret_cast<const int64_t*>(names + i * 16);
                const char* text = *reinterpret_cast<const char* const*>(names + i * 16 + 8);
                __dai_print_str(count, text);
                first = false;
                remaining &= ~memberValue;
            }
            if (first) __dai_print_i64(number);
            return;
        }
        for (int64_t i = 0; i < nameCount && i < valueCount; ++i) {
            int64_t memberValue = *reinterpret_cast<const int64_t*>(values + i * 8);
            if (memberValue != number) continue;
            int64_t count = *reinterpret_cast<const int64_t*>(names + i * 16);
            const char* text = *reinterpret_cast<const char* const*>(names + i * 16 + 8);
            __dai_print_str(count, text);
            return;
        }
        __dai_print_i64(number);
        break;
    }
    case 13: // TYPE: render the descriptor's name
        __dai_print_type_info(info);
        break;
    default:
        break;
    }
}

// Prints a format string that is only known at run time, together with an
// array of boxed values. The box layout matches codegen's "Any" ({descriptor, ptr}).
void __dai_print_dynamic(const char* fmt, int64_t fmtLen, const void* anys, int64_t count,
                       uint8_t addNewline) {
    struct AnyBox {
        int64_t tag;
        void* payload;
    };
    const AnyBox* boxes = static_cast<const AnyBox*>(anys);
    std::string out;

    auto appendBox = [&](const AnyBox& box) {
        // Field 0 is the address of the value's type descriptor (null for a
        // zero-initialized Any).
        const char* info = reinterpret_cast<const char*>(box.tag);
        if (!info) {
            if (!box.payload) {
                out.append("Any.{}");
                return;
            }
            __dai_format_fail("cannot format an Any without type metadata");
        }
        const char* value = static_cast<const char*>(box.payload);
        int64_t size = descriptorInt(info, 8, 8);
        if (!value && size > 0) {
            __dai_format_fail("cannot format an Any without payload storage");
        }
        int32_t kind = static_cast<int32_t>(descriptorInt(info, 0, 4));
        bool isSigned = descriptorInt(info, 16, 1) != 0;
        char buffer[400];
        switch (kind) {
        case 0: { // INTEGER
            int64_t number = 0;
            if (size == 1) {
                number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int8_t*>(value))
                                  : static_cast<int64_t>(*reinterpret_cast<const uint8_t*>(value));
            } else if (size == 2) {
                number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int16_t*>(value))
                                  : static_cast<int64_t>(*reinterpret_cast<const uint16_t*>(value));
            } else if (size == 4) {
                number = isSigned ? static_cast<int64_t>(*reinterpret_cast<const int32_t*>(value))
                                  : static_cast<int64_t>(*reinterpret_cast<const uint32_t*>(value));
            } else {
                number = *reinterpret_cast<const int64_t*>(value);
            }
            int n = 0;
            if (isSigned) {
                n = std::snprintf(buffer, sizeof(buffer), "%lld",
                                  static_cast<long long>(number));
            } else {
                n = std::snprintf(buffer, sizeof(buffer), "%llu",
                                  static_cast<unsigned long long>(number));
            }
            if (n > 0) out.append(buffer, static_cast<size_t>(n));
            break;
        }
        case 1: { // FLOAT
            double number = size == 4 ? static_cast<double>(*reinterpret_cast<const float*>(value))
                                      : *reinterpret_cast<const double*>(value);
            int n = dai_default_float_text(number, buffer, sizeof(buffer));
            if (n > 0) out.append(buffer, static_cast<size_t>(n));
            break;
        }
        case 2: // BOOL
            out.append(*reinterpret_cast<const uint8_t*>(value) ? "true" : "false");
            break;
        case 3: { // STRING
            int64_t count = *reinterpret_cast<const int64_t*>(value);
            const char* text = *reinterpret_cast<const char* const*>(value + 8);
            if (text && count > 0) out.append(text, static_cast<size_t>(count));
            break;
        }
        case 4: { // POINTER
            const void* pointer = *reinterpret_cast<const void* const*>(value);
            int n = std::snprintf(buffer, sizeof(buffer), "%p", pointer);
            if (n > 0) out.append(buffer, static_cast<size_t>(n));
            break;
        }
        default:
            break;
        }
    };

    int64_t next = 1;
    for (int64_t i = 0; i < fmtLen;) {
        char c = fmt[i];
        if (c == '\\' && i + 1 < fmtLen && fmt[i + 1] == '%') {
            out += '%';
            i += 2;
            continue;
        }
        if (c == '%') {
            int64_t position = 0;
            int64_t j = i + 1;
            if (j < fmtLen && fmt[j] >= '0' && fmt[j] <= '9') {
                while (j < fmtLen && fmt[j] >= '0' && fmt[j] <= '9') {
                    position = position * 10 + (fmt[j] - '0');
                    ++j;
                }
            } else {
                position = next++;
                // Only "%" and "%N" are placeholders; a letter after "%" is
                // ordinary text, matching the compiler's literal formatting.
            }
            if (position > 0 && position <= count) appendBox(boxes[position - 1]);
            i = j;
            continue;
        }
        out += c;
        ++i;
    }

    if (addNewline && (out.empty() || out.back() != '\n')) out += '\n';
    __dai_write_bytes(out.data(), out.size());
}

// Renders a "FormatInt" wrapper (internal/basic-context/print-types.jai). Its
// layout is the boxed value followed by the base, the minimum digit count, the
// padding byte, the comma group size and the comma string.
void __dai_print_format_int(const void* format) {
    if (!format) return;
    const char* f = static_cast<const char*>(format);
    const char* info = reinterpret_cast<const char*>(
        static_cast<uintptr_t>(*reinterpret_cast<const int64_t*>(f)));
    const char* payload = *reinterpret_cast<const char* const*>(f + 8);
    int64_t base = *reinterpret_cast<const int64_t*>(f + 16);
    int64_t minimumDigits = *reinterpret_cast<const int64_t*>(f + 24);
    char padding = static_cast<char>(f[32]);
    int64_t digitsPerComma = *reinterpret_cast<const uint16_t*>(f + 34);
    int64_t commaCount = *reinterpret_cast<const int64_t*>(f + 40);
    const char* commaData = *reinterpret_cast<const char* const*>(f + 48);
    if (!info || !payload) return;
    if (base < 2 || base > 64) base = 10;
    if (minimumDigits < 1) minimumDigits = 1;
    if (padding == 0) padding = '0';

    int32_t tag = static_cast<int32_t>(descriptorInt(info, 0, 4));
    int64_t size = descriptorInt(info, 8, 8);
    bool isSigned = descriptorInt(info, 16, 1) != 0;
    bool negative = false;
    uint64_t magnitude = 0;
    if (tag != 0 && tag != 11) return;
    if (isSigned) {
        int64_t number = 0;
        if (size == 1) number = *reinterpret_cast<const int8_t*>(payload);
        else if (size == 2) number = *reinterpret_cast<const int16_t*>(payload);
        else if (size == 4) number = *reinterpret_cast<const int32_t*>(payload);
        else number = *reinterpret_cast<const int64_t*>(payload);
        negative = number < 0;
        magnitude = negative ? static_cast<uint64_t>(0) - static_cast<uint64_t>(number)
                             : static_cast<uint64_t>(number);
    } else {
        if (size == 1) magnitude = *reinterpret_cast<const uint8_t*>(payload);
        else if (size == 2) magnitude = *reinterpret_cast<const uint16_t*>(payload);
        else if (size == 4) magnitude = *reinterpret_cast<const uint32_t*>(payload);
        else magnitude = *reinterpret_cast<const uint64_t*>(payload);
    }

    std::string digits;
    if (magnitude == 0) {
        digits = "0";
    } else {
        // Matches the prelude's "DIGITS": lowercase above 9 in small bases.
        const char* alphabet =
            "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.";
        while (magnitude > 0) {
            digits.insert(digits.begin(), alphabet[magnitude % static_cast<uint64_t>(base)]);
            magnitude /= static_cast<uint64_t>(base);
        }
    }
    while (static_cast<int64_t>(digits.size()) < minimumDigits) digits.insert(digits.begin(), padding);
    if (digitsPerComma > 0 && commaData && commaCount > 0) {
        std::string grouped;
        int64_t counter = 0;
        for (size_t i = digits.size(); i > 0; --i) {
            if (counter == digitsPerComma) {
                grouped.insert(0, commaData, static_cast<size_t>(commaCount));
                counter = 0;
            }
            grouped.insert(grouped.begin(), digits[i - 1]);
            ++counter;
        }
        digits.swap(grouped);
    }
    std::string text;
    if (negative) text += '-';
    text += digits;
    __dai_write_bytes(text.data(), text.size());
}

// Renders a "FormatFloat" wrapper: the boxed number followed by the width, the
// trailing width, the zero-removal mode, the notation mode, the separator
// characters and the sign prefix.
void __dai_print_format_float(const void* format) {
    if (!format) return;
    const char* f = static_cast<const char*>(format);
    const char* info = reinterpret_cast<const char*>(
        static_cast<uintptr_t>(*reinterpret_cast<const int64_t*>(f)));
    const char* payload = *reinterpret_cast<const char* const*>(f + 8);
    int64_t width = *reinterpret_cast<const int64_t*>(f + 16);
    int64_t trailingWidth = *reinterpret_cast<const int64_t*>(f + 24);
    int64_t zeroRemoval = *reinterpret_cast<const int64_t*>(f + 32);
    int64_t mode = *reinterpret_cast<const int64_t*>(f + 40);
    bool thousandSeparators = f[48] != 0;
    char thousandCharacter = f[49];
    char decimalCharacter = f[50];
    int64_t prefixMode = *reinterpret_cast<const int64_t*>(f + 56);
    if (!info || !payload) return;

    int32_t tag = static_cast<int32_t>(descriptorInt(info, 0, 4));
    int64_t size = descriptorInt(info, 8, 8);
    double number = 0.0;
    if (tag == 1) {
        number = size == 4 ? static_cast<double>(*reinterpret_cast<const float*>(payload))
                           : *reinterpret_cast<const double*>(payload);
    } else if (tag == 0) {
        if (size == 4) {
            number = descriptorInt(info, 16, 1) != 0
                         ? static_cast<double>(*reinterpret_cast<const int32_t*>(payload))
                         : static_cast<double>(*reinterpret_cast<const uint32_t*>(payload));
        } else {
            number = descriptorInt(info, 16, 1) != 0
                         ? static_cast<double>(*reinterpret_cast<const int64_t*>(payload))
                         : static_cast<double>(*reinterpret_cast<const uint64_t*>(payload));
        }
    } else {
        return;
    }

    char buffer[512];
    std::string text;
    if (!std::isfinite(number)) {
        text = number != number ? "nan" : (number < 0 ? "-inf" : "inf");
    } else if (mode == 1) { // .SCIENTIFIC
        int precision = trailingWidth >= 0 ? static_cast<int>(trailingWidth) : 6;
        int n = std::snprintf(buffer, sizeof(buffer), "%.*e", precision, number);
        if (n > 0) text.assign(buffer, static_cast<size_t>(n));
    } else if (trailingWidth >= 0) {
        int n = std::snprintf(buffer, sizeof(buffer), "%.*f",
                              static_cast<int>(trailingWidth), number);
        if (n > 0) text.assign(buffer, static_cast<size_t>(n));
        if (zeroRemoval == 0) { // .YES: drop insignificant trailing zeros
            size_t dot = text.find('.');
            if (dot != std::string::npos) {
                while (!text.empty() && text.back() == '0') text.pop_back();
                if (!text.empty() && text.back() == '.') text.pop_back();
            }
        }
    } else {
        for (int precision = 6; precision <= 17; ++precision) {
            int n = std::snprintf(buffer, sizeof(buffer), "%.*g", precision, number);
            if (n > 0) text.assign(buffer, static_cast<size_t>(n));
            if (std::strtod(text.c_str(), nullptr) == number) break;
        }
    }

    if (decimalCharacter != 0 && decimalCharacter != '.') {
        size_t dot = text.find('.');
        if (dot != std::string::npos) text[dot] = decimalCharacter;
    }
    if (thousandSeparators && thousandCharacter != 0) {
        size_t dot = text.find(decimalCharacter == 0 ? '.' : decimalCharacter);
        size_t end = dot == std::string::npos ? text.size() : dot;
        size_t start = (!text.empty() && (text[0] == '-' || text[0] == '+' || text[0] == ' ')) ? 1 : 0;
        std::string grouped;
        int64_t counter = 0;
        for (size_t i = end; i > start; --i) {
            if (counter == 3) {
                grouped.insert(grouped.begin(), thousandCharacter);
                counter = 0;
            }
            grouped.insert(grouped.begin(), text[i - 1]);
            ++counter;
        }
        text = text.substr(0, start) + grouped + text.substr(end);
    }
    if (!text.empty() && text[0] != '-' && text[0] != ' ') {
        if (prefixMode == 1) {
            text.insert(text.begin(), '+');
        } else if (prefixMode == 2) {
            text.insert(text.begin(), ' ');
        }
    }
    if (width > static_cast<int64_t>(text.size())) {
        text.insert(0, static_cast<size_t>(width - static_cast<int64_t>(text.size())), ' ');
    }
    __dai_write_bytes(text.data(), text.size());
}

void __dai_exit(int64_t code) {
    std::fflush(stdout);
    std::exit(static_cast<int>(code));
}

// Tracks live allocations so that freeing an interior/unknown pointer (for
// example after pointer arithmetic) cannot corrupt the heap.
static std::unordered_set<void*>& liveAllocations() {
    static std::unordered_set<void*>* set = new std::unordered_set<void*>();
    return *set;
}

// Raw malloc pointer and payload size of an over-aligned allocation.
struct AlignedBlock {
    void* raw = nullptr;
    int64_t size = 0;
};

// Maps an over-aligned allocation back to its raw malloc pointer.
static std::unordered_map<void*, AlignedBlock>& alignedBlocks() {
    static auto* map = new std::unordered_map<void*, AlignedBlock>();
    return *map;
}

void* __dai_alloc(int64_t size) {
    if (size <= 0) size = 1;
    void* memory = std::malloc(static_cast<size_t>(size));
    if (memory) liveAllocations().insert(memory);
    return memory;
}

void* __dai_resize(void* ptr, int64_t newSize) {
    if (newSize <= 0) newSize = 1;
    if (ptr && liveAllocations().count(ptr) == 0) {
        // Unknown base pointer: allocate fresh rather than calling realloc.
        return __dai_alloc(newSize);
    }
    auto aligned = ptr ? alignedBlocks().find(ptr) : alignedBlocks().end();
    if (ptr && aligned != alignedBlocks().end()) {
        // realloc cannot take the interior pointer of an over-aligned block.
        void* memory = __dai_alloc(newSize);
        if (memory) {
            int64_t copied = aligned->second.size < newSize ? aligned->second.size : newSize;
            std::memcpy(memory, ptr, static_cast<size_t>(copied));
        }
        liveAllocations().erase(ptr);
        std::free(aligned->second.raw);
        alignedBlocks().erase(aligned);
        return memory;
    }
    if (ptr) liveAllocations().erase(ptr);
    void* memory = std::realloc(ptr, static_cast<size_t>(newSize));
    if (memory) liveAllocations().insert(memory);
    return memory;
}

void __dai_dealloc(void* ptr) {
    if (!ptr) return;
    auto aligned = alignedBlocks().find(ptr);
    if (aligned != alignedBlocks().end()) {
        liveAllocations().erase(ptr);
        std::free(aligned->second.raw);
        alignedBlocks().erase(aligned);
        return;
    }
    auto it = liveAllocations().find(ptr);
    if (it == liveAllocations().end()) return;
    liveAllocations().erase(it);
    std::free(ptr);
}

// Allocates with a requested alignment. The raw malloc pointer is stored just
// before the returned address so it can be recovered by __dai_dealloc.
void* __dai_alloc_aligned(int64_t size, int64_t alignment) {
    if (size <= 0) size = 1;
    if (alignment <= 16) return __dai_alloc(size);
    size_t extra = static_cast<size_t>(alignment) + sizeof(void*);
    void* raw = std::malloc(static_cast<size_t>(size) + extra);
    if (!raw) return nullptr;
    uintptr_t base = reinterpret_cast<uintptr_t>(raw) + sizeof(void*);
    uintptr_t aligned = (base + static_cast<uintptr_t>(alignment) - 1) &
                        ~(static_cast<uintptr_t>(alignment) - 1);
    void* result = reinterpret_cast<void*>(aligned);
    reinterpret_cast<void**>(aligned)[-1] = raw;
    liveAllocations().insert(result);
    alignedBlocks()[result] = AlignedBlock{raw, size};
    return result;
}

void* __dai_default_alloc(void* allocator, int64_t size, int64_t alignment,
                          void* oldMemory, int64_t oldSize) {
    (void)allocator;
    void* memory = nullptr;
    if (!oldMemory) {
        memory = __dai_alloc_aligned(size, alignment);
    } else if (alignment > 16) {
        // Reallocating an over-aligned block would pass an interior pointer to
        // realloc, and growing a plain block into one that needs alignment has
        // to move it too, so copy into fresh aligned storage.
        memory = __dai_alloc_aligned(size, alignment);
        if (memory) {
            std::memcpy(memory, oldMemory,
                        static_cast<size_t>(oldSize < size ? oldSize : size));
            __dai_dealloc(oldMemory);
        }
    } else {
        memory = __dai_resize(oldMemory, size);
    }
    return memory;
}

void __dai_default_free(void* allocator, void* memory) {
    (void)allocator;
    __dai_dealloc(memory);
}

void __dai_sleep_ms(int64_t milliseconds) {
    if (milliseconds <= 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

int64_t __dai_current_time_seconds() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::seconds>(now).count();
}

// Fills "result" (Basic's "tm": nine 32-bit ints) with the broken-down time.
// Only those nine fields are copied because glibc's "struct tm" carries extra
// members beyond the portable ones.
static int32_t fill_broken_down_time(void* result, const int64_t* seconds, bool utc) {
    if (!result || !seconds) return -1;
    std::time_t when = static_cast<std::time_t>(*seconds);
    std::tm value{};
#ifdef _WIN32
    int status = utc ? gmtime_s(&value, &when) : localtime_s(&value, &when);
    if (status != 0) return -1;
#else
    std::tm* converted = utc ? gmtime_r(&when, &value) : localtime_r(&when, &value);
    if (!converted) return -1;
#endif
    std::memcpy(result, &value, 9 * sizeof(int32_t));
    return 0;
}

int32_t __dai_localtime64(void* result, const int64_t* seconds) {
    return fill_broken_down_time(result, seconds, false);
}

int32_t __dai_gmtime64(void* result, const int64_t* seconds) {
    return fill_broken_down_time(result, seconds, true);
}

// Formats an integer into a small rotating set of static buffers. The extra
// slots keep several formatted values alive within one print call.
const char* __dai_format_int(int64_t value, int64_t base, int64_t minimumDigits,
                           int64_t digitsPerComma, const char* comma, int64_t commaLength,
                           int64_t* outLength) {
    static char buffers[8][192];
    static int slot = 0;
    char* out = buffers[slot];
    slot = (slot + 1) % 8;

    if (base < 2 || base > 64) base = 10;
    if (minimumDigits < 0) minimumDigits = 0;
    if (digitsPerComma < 0) digitsPerComma = 0;
    const char* digits =
        "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.";

    char reversed[72];
    int count = 0;
    bool negative = value < 0;
    uint64_t magnitude = negative ? static_cast<uint64_t>(-(value + 1)) + 1
                                  : static_cast<uint64_t>(value);
    if (magnitude == 0) reversed[count++] = '0';
    while (magnitude > 0 && count < 72) {
        reversed[count++] = digits[magnitude % static_cast<uint64_t>(base)];
        magnitude /= static_cast<uint64_t>(base);
    }
    while (count < minimumDigits && count < 72) reversed[count++] = '0';

    // Most significant digit first, with the separator every "digitsPerComma"
    // digits counted from the right.
    char forward[72];
    for (int i = 0; i < count; ++i) forward[i] = reversed[count - 1 - i];

    int position = 0;
    if (negative) out[position++] = '-';
    for (int i = 0; i < count; ++i) {
        if (digitsPerComma > 0 && comma && commaLength > 0 && i > 0 &&
            (count - i) % digitsPerComma == 0) {
            for (int64_t k = 0; k < commaLength && position < 190; ++k) out[position++] = comma[k];
        }
        out[position++] = forward[i];
    }
    out[position] = 0;
    if (outLength) *outLength = position;
    return out;
}

// Formats a float. "width" pads the integer part with leading zeros,
// "trailingWidth" fixes the number of fractional digits, "zeroRemoval" trims
// trailing zeros, and "scientific" switches to "%.Ne" notation.
const char* __dai_format_float(double value, int64_t width, int64_t trailingWidth,
                             int64_t zeroRemoval, int64_t scientific, int64_t* outLength) {
    static char buffers[8][128];
    static int slot = 0;
    char* out = buffers[slot];
    slot = (slot + 1) % 8;

    char temp[128];
    if (scientific) {
        int precision = trailingWidth > 0 ? static_cast<int>(trailingWidth) : 6;
        std::snprintf(temp, sizeof(temp), "%.*e", precision, value);
    } else {
        int precision = trailingWidth >= 0 ? static_cast<int>(trailingWidth) : 6;
        std::snprintf(temp, sizeof(temp), "%.*f", precision, value);
        if (zeroRemoval) {
            char* dot = std::strchr(temp, '.');
            if (dot) {
                char* end = temp + std::strlen(temp) - 1;
                while (end > dot && *end == '0') *end-- = 0;
                if (end == dot) *end = 0;
            }
        }
    }

    // Left-pad with spaces when the result is narrower than the requested
    // minimum field width.
    int64_t length = static_cast<int64_t>(std::strlen(temp));
    int position = 0;
    for (int64_t i = width - length; i > 0; --i) out[position++] = ' ';
    for (const char* c = temp; *c; ++c) out[position++] = *c;
    out[position] = 0;
    if (outLength) *outLength = position;
    return out;
}

namespace {

struct ArenaBlock {
    ArenaBlock* next;
    size_t used;
    size_t capacity;
};

ArenaBlock* g_arena = nullptr;

void* arenaAlloc(int64_t size, int64_t alignment) {
    if (size <= 0) size = 1;
    if (alignment < 8) alignment = 8;
    size_t need = static_cast<size_t>(size);
    size_t align = static_cast<size_t>(alignment);

    for (;;) {
        if (!g_arena) {
            size_t capacity = 64 * 1024;
            if (need > capacity) capacity = need;
            auto* block = static_cast<ArenaBlock*>(std::malloc(sizeof(ArenaBlock) + capacity));
            if (!block) return nullptr;
            block->next = nullptr;
            block->used = 0;
            block->capacity = capacity;
            g_arena = block;
        }
        size_t padding = (align - (g_arena->used % align)) % align;
        if (g_arena->used + padding + need <= g_arena->capacity) {
            char* base = reinterpret_cast<char*>(g_arena + 1);
            void* memory = base + g_arena->used + padding;
            g_arena->used += padding + need;
            return memory;
        }
        size_t capacity = 64 * 1024;
        if (need > capacity) capacity = need;
        auto* block = static_cast<ArenaBlock*>(std::malloc(sizeof(ArenaBlock) + capacity));
        if (!block) return nullptr;
        block->next = g_arena;
        block->used = 0;
        block->capacity = capacity;
        g_arena = block;
    }
}

} // namespace

void* __dai_temp_alloc(void* allocator, int64_t size, int64_t alignment,
                       void* oldMemory, int64_t oldSize) {
    (void)allocator;
    void* memory = arenaAlloc(size, alignment);
    if (memory && oldMemory && oldSize > 0) {
        std::memcpy(memory, oldMemory,
                    static_cast<size_t>(oldSize < size ? oldSize : size));
    }
    return memory;
}

void __dai_temp_free(void* allocator, void* memory) {
    // A bump allocator frees everything at once via __dai_temp_reset.
    (void)allocator;
    (void)memory;
}

// The Jai allocator protocol carries no alignment, so the default allocator
// over-aligns blocks of a cache line or more, like the stdlib's
// "Default_Allocator": a type declared "#align 64" has a size that is a
// multiple of 64, which makes plain allocations honor it.
static int64_t jaiBlockAlignment(int64_t size) { return size >= 64 ? 64 : 16; }

// Jai-style entry point for the default heap allocator. ".IS_THIS_YOURS" claims
// any pointer it is handed, so a default-allocated block is owned by exactly one
// allocator. Modes follow the prelude's "Allocator_Mode" enum; the third
// argument of ".RESIZE" is the old size.
void* __dai_default_allocator_proc(int64_t mode, int64_t size, int64_t oldSize,
                                   void* oldPointer, void* data) {
    (void)data;
    switch (mode) {
    case 0: // .ALLOCATE
        return __dai_default_alloc(nullptr, size, jaiBlockAlignment(size), nullptr, 0);
    case 1: // .RESIZE
        return __dai_default_alloc(nullptr, size, jaiBlockAlignment(size), oldPointer,
                                   oldSize);
    case 2: // .FREE
        __dai_dealloc(oldPointer);
        return nullptr;
    case 9: // .IS_THIS_YOURS
        return oldPointer;
    case 10: { // .CAPS
        // MULTIPLE_THREADS | FREE | ACTUALLY_RESIZE | IS_THIS_YOURS |
        // HINT_I_AM_A_GENERAL_HEAP_ALLOCATOR. Callers such as the memory
        // debugger skip releasing records for allocators that cannot free.
        constexpr uintptr_t caps = 0x1 | 0x4 | 0x8 | 0x10 | 0x02000000;
        return reinterpret_cast<void*>(caps);
    }
    default:
        return nullptr;
    }
}

uint64_t __dai_sign_mask(const uint8_t* source, int64_t width) {
    uint64_t bits = 0;
    if (!source) return 0;
    if (width > 64) width = 64;
    for (int64_t i = 0; i < width; ++i) {
        bits |= static_cast<uint64_t>(source[i] >> 7) << i;
    }
    return bits;
}

// The CPUID instruction, for `#asm { cpuid a, b, c, d; }`: leaf and subleaf
// go in eax/ecx, the four results come back in eax/ebx/ecx/edx.
void __dai_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* a, uint32_t* b,
                 uint32_t* c, uint32_t* d) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
#if defined(_MSC_VER)
    int regs[4] = {0, 0, 0, 0};
    __cpuidex(regs, static_cast<int>(leaf), static_cast<int>(subleaf));
    eax = static_cast<uint32_t>(regs[0]);
    ebx = static_cast<uint32_t>(regs[1]);
    ecx = static_cast<uint32_t>(regs[2]);
    edx = static_cast<uint32_t>(regs[3]);
#elif defined(__i386__) || defined(__x86_64__)
    __cpuid_count(leaf, subleaf, eax, ebx, ecx, edx);
#endif
    if (a) *a = eax;
    if (b) *b = ebx;
    if (c) *c = ecx;
    if (d) *d = edx;
}

// RDTSC/RDTSCP and the RDRAND/RDSEED attempts, for `#asm { rdtsc high, low; }`
// and the Machine_X64 wrappers. A host without the instruction reports 0.
uint64_t __dai_rdtsc() {
#if defined(_MSC_VER)
    return __rdtsc();
#elif defined(__i386__) || defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
}

uint64_t __dai_rdtscp(uint32_t* auxiliary) {
    uint32_t aux = 0;
#if defined(_MSC_VER)
    uint64_t value = __rdtscp(&aux);
#elif defined(__x86_64__) || defined(__i386__)
    uint64_t value = __builtin_ia32_rdtscp(&aux);
#else
    uint64_t value = 0;
#endif
    if (auxiliary) *auxiliary = aux;
    return value;
}

int32_t __dai_rdrand64(uint64_t* result) {
    uint64_t value = 0;
    int ok = 0;
#if defined(_MSC_VER)
    unsigned __int64 bits = 0;
    ok = _rdrand64_step(&bits);
    value = static_cast<uint64_t>(bits);
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    unsigned long long bits = 0;
    ok = __builtin_ia32_rdrand64_step(&bits);
    value = static_cast<uint64_t>(bits);
#endif
    if (result) *result = value;
    return ok;
}

int32_t __dai_rdseed64(uint64_t* result) {
    uint64_t value = 0;
    int ok = 0;
#if defined(_MSC_VER)
    unsigned __int64 bits = 0;
    ok = _rdseed64_step(&bits);
    value = static_cast<uint64_t>(bits);
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    unsigned long long bits = 0;
    ok = __builtin_ia32_rdseed64_step(&bits);
    value = static_cast<uint64_t>(bits);
#endif
    if (result) *result = value;
    return ok;
}

// AESDEC and PSHUFB on one 128-bit vector. The "#asm" code generator calls
// these instead of synthesizing the instruction in IR; a host without the
// instruction leaves the result zero.
void __dai_aesdec128(const void* a, const void* b, void* out) {
    uint8_t result[16] = {0};
#if defined(_MSC_VER) || (defined(__x86_64__) && defined(__AES__))
    __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a));
    __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(result), _mm_aesdec_si128(va, vb));
#endif
    if (out) memcpy(out, result, sizeof(result));
}

void __dai_pshufb128(const void* a, const void* b, void* out) {
    uint8_t result[16] = {0};
#if defined(_MSC_VER) || (defined(__x86_64__) && defined(__SSSE3__))
    __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a));
    __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(result), _mm_shuffle_epi8(va, vb));
#endif
    if (out) memcpy(out, result, sizeof(result));
}

void __dai_byte_lookup(uint8_t* dest, const uint8_t* table, const uint8_t* indices,
                       int64_t width) {
    if (!dest || !table || !indices) return;
    for (int64_t i = 0; i < width; ++i) {
        // The table is one 16-byte block; indices of 16 and up give 0.
        dest[i] = indices[i] < 16 ? table[indices[i]] : 0;
    }
}

void* __dai_temp_allocator_proc(int64_t mode, int64_t size, int64_t alignment,
                                void* oldPointer, void* data) {
    (void)data;
    switch (mode) {
    case 0: // .ALLOCATE
    case 1: // .RESIZE (the bump allocator copies into fresh storage)
        return __dai_temp_alloc(nullptr, size, alignment, oldPointer, size);
    case 9: // .IS_THIS_YOURS
        return oldPointer;
    default:
        return nullptr;
    }
}

void __dai_temp_reset(void* context) {
    (void)context;
    for (ArenaBlock* block = g_arena; block; block = block->next) {
        block->used = 0;
    }
}

namespace {

// Mirrors the layout of the built-in "Allocator"/"Context" declarations in
// the prelude. Kept in sync manually; the fields are plain values.
using AllocProc = void* (*)(void*, int64_t, int64_t, void*, int64_t);
using FreeProc = void (*)(void*, void*);

// The prelude's "Allocator" is two pointers, and "context.allocator" follows
// "context_info" and "thread_index" (offset 16).
struct AllocatorRepr {
    void* proc;
    void* data;
};

struct ContextPrefix {
    void* context_info;
    int64_t thread_index;
    AllocatorRepr allocator;
};

void* callAlloc(ContextPrefix* ctx, void* oldData, int64_t bytes, int64_t alignment,
                int64_t oldBytes) {
    (void)ctx;
    return __dai_default_alloc(nullptr, bytes, alignment, oldData, oldBytes);
}

} // namespace

void __dai_init_context(void* context) {
    auto* ctx = static_cast<ContextPrefix*>(context);
    if (!ctx) return;
    ctx->allocator.proc = reinterpret_cast<void*>(&__dai_default_allocator_proc);
    ctx->allocator.data = nullptr;
}

void* __dai_array_grow(void* context, void* oldData, int64_t newBytes, int64_t alignment,
                     int64_t oldBytes) {
    return callAlloc(static_cast<ContextPrefix*>(context), oldData, newBytes, alignment,
                     oldBytes);
}

void __dai_array_release(void* context, void* data) {
    if (!data) return;
    auto* ctx = static_cast<ContextPrefix*>(context);
    if (!ctx || !ctx->allocator.proc) {
        __dai_dealloc(data);
        return;
    }
    __dai_default_allocator_proc(2 /* .FREE */, 0, 0, data, nullptr);
}

void __dai_array_ordered_remove_by_index(void* array, int64_t index, int64_t elementSize) {
    if (!array || elementSize <= 0) return;
    struct ArrayHeader {
        int64_t count;
        char* data;
        int64_t capacity;
    };
    auto* header = static_cast<ArrayHeader*>(array);
    if (!header->data || index < 0 || index >= header->count) return;
    int64_t tail = header->count - index - 1;
    if (tail > 0) {
        std::memmove(header->data + index * elementSize,
                     header->data + (index + 1) * elementSize,
                     static_cast<size_t>(tail * elementSize));
    }
    header->count -= 1;
}

void __dai_assert_fail(const char* message, int64_t line) {
    std::fflush(stdout);
    std::fprintf(stderr, "assertion failed at line %lld: %s\n",
                 static_cast<long long>(line), message ? message : "");
    std::exit(1);
}

int64_t __dai_string_eq(int64_t aLen, const char* aData, int64_t bLen, const char* bData) {
    if (aLen != bLen) return 0;
    if (aLen == 0) return 1;
    return std::memcmp(aData, bData, static_cast<size_t>(aLen)) == 0 ? 1 : 0;
}

int64_t __dai_string_cmp(int64_t aLen, const char* aData, int64_t bLen, const char* bData) {
    int64_t n = aLen < bLen ? aLen : bLen;
    int result = n > 0 ? std::memcmp(aData, bData, static_cast<size_t>(n)) : 0;
    if (result != 0) return result < 0 ? -1 : 1;
    if (aLen == bLen) return 0;
    return aLen < bLen ? -1 : 1;
}

int64_t __dai_time_ns() {
    using namespace std::chrono;
    static const steady_clock::time_point start = steady_clock::now();
    return duration_cast<nanoseconds>(steady_clock::now() - start).count();
}

double __dai_seconds_since_init() {
    return static_cast<double>(__dai_time_ns()) / 1e9;
}

double __dai_sin(double x) { return std::sin(x); }
double __dai_cos(double x) { return std::cos(x); }
double __dai_tan(double x) { return std::tan(x); }
double __dai_atan2(double y, double x) { return std::atan2(y, x); }
double __dai_pow(double x, double y) { return std::pow(x, y); }
double __dai_sqrt(double x) { return std::sqrt(x); }

// --- tprint capture -------------------------------------------------------
static std::vector<std::string> g_capture_saved;

void __dai_capture_begin() {
    g_capture_saved.push_back(std::move(g_capture_buffer));
    g_capture_buffer.clear();
    g_capture_active = true;
}

const char* __dai_capture_end(int64_t* outLength) {
    size_t n = g_capture_buffer.size();
    char* out = static_cast<char*>(std::malloc(n + 1));
    if (!out) {
        if (outLength) *outLength = 0;
        return nullptr;
    }
    if (n > 0) std::memcpy(out, g_capture_buffer.data(), n);
    out[n] = 0;
    if (outLength) *outLength = static_cast<int64_t>(n);
    g_capture_buffer.clear();
    if (!g_capture_saved.empty()) {
        g_capture_buffer = std::move(g_capture_saved.back());
        g_capture_saved.pop_back();
        g_capture_active = !g_capture_saved.empty();
    } else {
        g_capture_active = false;
    }
    return out;
}

void __dai_capture_release(void* data) {
    std::free(data);
}

// Mirrors the prelude's "String_Builder" (internal/basic-builder-types). The
// inline buffer starts after the 40-byte builder header; its size and the
// Buffer header's size are passed by the compiler, because they follow the
// module's "ENABLE_ASSERT" ("STRING_BUILDER_BUFFER_SIZE :: 4096 - size_of(Buffer)").
void __dai_builder_append_bytes(void* builder, const char* data, int64_t length,
                                int64_t header_bytes, int64_t inline_bytes,
                                void* allocator_proc, void* allocator_data) {
    if (!builder || !data || length <= 0) return;
    using AllocProc = void* (*)(int64_t, int64_t, int64_t, void*, void*);
    // String_Builder: initialized(1), failed(1), pad, subsequent_buffer_size,
    // allocator{proc,data}, current_buffer, then the inline bytes.
    char* b = static_cast<char*>(builder);
    if (b[1]) return; // failed
    if (header_bytes < 16) header_bytes = 32;
    if (inline_bytes <= header_bytes) inline_bytes = 4096;

    auto countOf = [](char* buffer) -> int64_t& {
        return *reinterpret_cast<int64_t*>(buffer);
    };
    auto allocatedOf = [](char* buffer) -> int64_t& {
        return *reinterpret_cast<int64_t*>(buffer + 8);
    };
    auto nextOf = [](char* buffer, int64_t header) -> void*& {
        return *reinterpret_cast<void**>(buffer + header - 8);
    };
    int64_t& subsequent = *reinterpret_cast<int64_t*>(b + 8);
    void*& allocProc = *reinterpret_cast<void**>(b + 16);
    void*& allocData = *reinterpret_cast<void**>(b + 24);
    void*& current = *reinterpret_cast<void**>(b + 32);

    if (!b[0]) {
        char* base = b + 40;
        countOf(base) = 0;
        allocatedOf(base) = inline_bytes - header_bytes;
        nextOf(base, header_bytes) = nullptr;
        if (header_bytes >= 32) *reinterpret_cast<int64_t*>(base + 16) = 0;
        current = base;
        if (subsequent < 1) subsequent = inline_bytes;
        allocProc = allocator_proc;
        allocData = allocator_data;
        b[0] = 1;
    }

    char* buffer = static_cast<char*>(current);
    if (!buffer || length > allocatedOf(buffer) - countOf(buffer)) {
        int64_t capacity = subsequent > 0 ? subsequent : inline_bytes;
        if (capacity < length) capacity = length;
        void* memory = nullptr;
        if (allocProc) {
            memory = reinterpret_cast<AllocProc>(allocProc)(0 /* .ALLOCATE */,
                                                           header_bytes + capacity, 0,
                                                           nullptr, allocData);
        }
        if (!memory) memory = __dai_alloc(header_bytes + capacity);
        if (!memory) {
            b[1] = 1;
            return;
        }
        char* fresh = static_cast<char*>(memory);
        countOf(fresh) = 0;
        allocatedOf(fresh) = capacity;
        nextOf(fresh, header_bytes) = nullptr;
        if (header_bytes >= 32) *reinterpret_cast<int64_t*>(fresh + 16) = 0;
        if (buffer) nextOf(buffer, header_bytes) = fresh;
        current = fresh;
        buffer = fresh;
    }

    char* destination = buffer + header_bytes + countOf(buffer);
    std::memcpy(destination, data, static_cast<size_t>(length));
    countOf(buffer) += length;
}

// --- random ---------------------------------------------------------------
static uint64_t g_random_state = 0x853c49e6748fea9bULL;

void __dai_random_seed(uint64_t seed) {
    g_random_state = seed ? seed : 0x9e3779b97f4a7c15ULL;
}

uint64_t __dai_random_next() {
    uint64_t z = (g_random_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

// --- string helpers -------------------------------------------------------
void* __dai_to_c_string(const char* data, int64_t count) {
    char* out = static_cast<char*>(__dai_alloc(count + 1));
    if (!out) return nullptr;
    if (count > 0) std::memcpy(out, data, static_cast<size_t>(count));
    out[count] = 0;
    return out;
}

int64_t __dai_c_style_strlen(const char* data) {
    return data ? static_cast<int64_t>(std::strlen(data)) : 0;
}

int64_t __dai_memcmp(const void* a, const void* b, int64_t count) {
    if (count <= 0) return 0;
    return static_cast<int64_t>(std::memcmp(a, b, static_cast<size_t>(count)));
}

// --- stack switching -------------------------------------------------------
//
// "Extensions/Io" runs fibers of its own; the platform's fiber API supplies the
// register and stack switching. The I/O scheduler supplies the stack, but the
// system allocates the one it switches onto.
#ifdef _WIN32
namespace {
struct DaiFiberStart {
    void (*entry)(void*);
    void* data;
};
VOID CALLBACK daiFiberTrampoline(void* raw) {
    DaiFiberStart* start = static_cast<DaiFiberStart*>(raw);
    void (*entry)(void*) = start->entry;
    void* data = start->data;
    std::free(start);
    entry(data);
    // A fiber's entry never returns; if it does, nothing can resume it.
    ExitThread(0);
}
} // namespace

// Each fiber keeps its own "context" value: the scheduler pushes a context
// when a fiber starts and never pops it until the fiber ends, so a switch has
// to save the leaving fiber's value and restore the entering one's.
static std::unordered_map<void*, std::vector<unsigned char>> g_fiberContexts;

void __dai_fiber_init(void* context, void* stack, int64_t size, void* entry, void* data) {
    (void)stack;
    (void)size;
    DaiFiberStart* start = static_cast<DaiFiberStart*>(std::malloc(sizeof(DaiFiberStart)));
    if (!start) return;
    start->entry = reinterpret_cast<void (*)(void*)>(entry);
    start->data = data;
    void* fiber = CreateFiberEx(0, 0, FIBER_FLAG_FLOAT_SWITCH, daiFiberTrampoline, start);
    *static_cast<void**>(context) = fiber;
    // A pooled context address may still hold the previous fiber's context.
    g_fiberContexts.erase(context);
}

void __dai_fiber_switch(void* from, void* to, void* contextPointer, int64_t contextSize) {
    void* target = *static_cast<void**>(to);
    if (contextPointer && contextSize > 0) {
        unsigned char* bytes = static_cast<unsigned char*>(contextPointer);
        auto& saved = g_fiberContexts[from];
        saved.assign(bytes, bytes + contextSize);
        auto entering = g_fiberContexts.find(to);
        if (entering != g_fiberContexts.end() &&
            static_cast<int64_t>(entering->second.size()) == contextSize) {
            std::memcpy(bytes, entering->second.data(), static_cast<size_t>(contextSize));
        }
    }
    if (!IsThreadAFiber()) {
        void* threadFiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (threadFiber) *static_cast<void**>(from) = threadFiber;
    } else if (*static_cast<void**>(from) == nullptr) {
        *static_cast<void**>(from) = GetCurrentFiber();
    }
    if (target) SwitchToFiber(target);
}

void __dai_fiber_free(void* context) {
    void* fiber = *static_cast<void**>(context);
    if (fiber && fiber != GetCurrentFiber()) DeleteFiber(fiber);
    *static_cast<void**>(context) = nullptr;
    g_fiberContexts.erase(context);
}
#else
#include <ucontext.h>
// POSIX builds use ucontext for the same stack switching. The context's
// storage is a ucontext_t plus the start record, kept in one allocation.
struct DaiFiberBlock {
    ucontext_t context;
    void (*entry)(void*);
    void* data;
    void* stack;
    int64_t size;
};
static void daiFiberEntry(uintptr_t raw) {
    DaiFiberBlock* block = reinterpret_cast<DaiFiberBlock*>(raw);
    void (*entry)(void*) = block->entry;
    void* data = block->data;
    entry(data);
    _exit(0);
}
void __dai_fiber_init(void* context, void* stack, int64_t size, void* entry, void* data) {
    DaiFiberBlock* block = static_cast<DaiFiberBlock*>(std::calloc(1, sizeof(DaiFiberBlock)));
    if (!block) return;
    block->entry = reinterpret_cast<void (*)(void*)>(entry);
    block->data = data;
    block->stack = stack;
    block->size = size;
    getcontext(&block->context);
    block->context.uc_stack.ss_sp = stack;
    block->context.uc_stack.ss_size = static_cast<size_t>(size);
    block->context.uc_link = nullptr;
    makecontext(&block->context, reinterpret_cast<void (*)()>(daiFiberEntry), 1,
                reinterpret_cast<uintptr_t>(block));
    *static_cast<DaiFiberBlock**>(context) = block;
}
static std::unordered_map<void*, std::vector<unsigned char>> g_fiberContexts;
void __dai_fiber_switch(void* from, void* to, void* contextPointer, int64_t contextSize) {
    DaiFiberBlock* target = *static_cast<DaiFiberBlock**>(to);
    if (!target) return;
    if (contextPointer && contextSize > 0) {
        unsigned char* bytes = static_cast<unsigned char*>(contextPointer);
        auto& saved = g_fiberContexts[from];
        saved.assign(bytes, bytes + contextSize);
        auto entering = g_fiberContexts.find(to);
        if (entering != g_fiberContexts.end() &&
            static_cast<int64_t>(entering->second.size()) == contextSize) {
            std::memcpy(bytes, entering->second.data(), static_cast<size_t>(contextSize));
        }
    }
    if (*static_cast<DaiFiberBlock**>(from) == nullptr) {
        DaiFiberBlock* current = static_cast<DaiFiberBlock*>(std::calloc(1, sizeof(DaiFiberBlock)));
        if (!current) return;
        *static_cast<DaiFiberBlock**>(from) = current;
        swapcontext(&current->context, &target->context);
        return;
    }
    swapcontext(&(*static_cast<DaiFiberBlock**>(from))->context, &target->context);
}
void __dai_fiber_free(void* context) {
    DaiFiberBlock* block = *static_cast<DaiFiberBlock**>(context);
    if (block) std::free(block);
    *static_cast<DaiFiberBlock**>(context) = nullptr;
    g_fiberContexts.erase(context);
}
#endif

// --- file system ----------------------------------------------------------
static std::string __dai_path_string(const char* path, int64_t count) {
    if (!path || count <= 0) return std::string();
    return std::string(path, static_cast<size_t>(count));
}

void* __dai_file_open(const char* path, int64_t pathCount, uint8_t forWriting,
                    uint8_t keepExistingContent) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return nullptr;
    const char* mode = "rb";
    if (forWriting) mode = keepExistingContent ? "rb+" : "wb";
    FILE* f = std::fopen(p.c_str(), mode);
    if (!f && forWriting && keepExistingContent) {
        f = std::fopen(p.c_str(), "wb");
    }
    return f;
}

int64_t __dai_file_length(void* handle) {
    FILE* f = static_cast<FILE*>(handle);
    if (!f) return 0;
    long current = std::ftell(f);
    std::fseek(f, 0, SEEK_END);
    long length = std::ftell(f);
    std::fseek(f, current, SEEK_SET);
    return length < 0 ? 0 : static_cast<int64_t>(length);
}

uint8_t __dai_file_set_position(void* handle, int64_t position) {
    FILE* f = static_cast<FILE*>(handle);
    if (!f) return 0;
    return std::fseek(f, static_cast<long>(position), SEEK_SET) == 0 ? 1 : 0;
}

uint8_t __dai_file_write(void* handle, const char* data, int64_t count) {
    FILE* f = static_cast<FILE*>(handle);
    if (!f) return 0;
    if (count <= 0) return 1;
    return std::fwrite(data, 1, static_cast<size_t>(count), f) ==
                   static_cast<size_t>(count)
               ? 1
               : 0;
}

uint8_t __dai_file_read(void* handle, char* data, int64_t count) {
    FILE* f = static_cast<FILE*>(handle);
    if (!f) return 0;
    if (count <= 0) return 1;
    return std::fread(data, 1, static_cast<size_t>(count), f) ==
                   static_cast<size_t>(count)
               ? 1
               : 0;
}

uint8_t __dai_file_close(void* handle) {
    FILE* f = static_cast<FILE*>(handle);
    if (!f) return 0;
    return std::fclose(f) == 0 ? 1 : 0;
}

uint8_t __dai_write_entire_file(const char* path, int64_t pathCount, const char* data,
                              int64_t count) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return 0;
    bool ok = true;
    if (count > 0) {
        ok = std::fwrite(data, 1, static_cast<size_t>(count), f) ==
             static_cast<size_t>(count);
    }
    std::fclose(f);
    return ok ? 1 : 0;
}

void* __dai_read_entire_file(const char* path, int64_t pathCount, int64_t* outCount) {
    if (outCount) *outCount = 0;
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return nullptr;
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return nullptr;
    std::fseek(f, 0, SEEK_END);
    long length = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (length < 0) {
        std::fclose(f);
        return nullptr;
    }
    char* data = static_cast<char*>(__dai_alloc(length + 1));
    if (!data) {
        std::fclose(f);
        return nullptr;
    }
    size_t read = length > 0 ? std::fread(data, 1, static_cast<size_t>(length), f) : 0;
    std::fclose(f);
    data[read] = 0;
    if (outCount) *outCount = static_cast<int64_t>(read);
    return data;
}

uint8_t __dai_make_directory(const char* path, int64_t pathCount) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
#ifdef _WIN32
    int result = _mkdir(p.c_str());
#else
    int result = mkdir(p.c_str(), 0777);
#endif
    if (result == 0) return 1;
    struct stat info;
    if (stat(p.c_str(), &info) == 0) return 1;
    return 0;
}

uint8_t __dai_file_exists(const char* path, int64_t pathCount) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return 0;
    std::fclose(f);
    return 1;
}

uint8_t __dai_file_delete(const char* path, int64_t pathCount) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
    return std::remove(p.c_str()) == 0 ? 1 : 0;
}

int64_t __dai_file_modtime_and_size(const char* path, int64_t pathCount,
                                  int64_t* outSize) {
    if (outSize) *outSize = 0;
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return -1;
    struct stat info;
    if (stat(p.c_str(), &info) != 0) return -1;
    if (outSize) *outSize = static_cast<int64_t>(info.st_size);
    return static_cast<int64_t>(info.st_mtime);
}

// --- threads and locks ----------------------------------------------------
struct DaiThreadHandle {
    std::thread thread;
};

void* __dai_thread_create(void (*entry)(void*), void* data) {
    if (!entry) return nullptr;
    try {
        auto* handle = new DaiThreadHandle();
        handle->thread = std::thread(entry, data);
        return handle;
    } catch (...) {
        return nullptr;
    }
}

void __dai_thread_join(void* handle) {
    auto* threadHandle = static_cast<DaiThreadHandle*>(handle);
    if (!threadHandle) return;
    if (threadHandle->thread.joinable()) threadHandle->thread.join();
    delete threadHandle;
}

void* __dai_mutex_create() {
    try {
        return new std::mutex();
    } catch (...) {
        return nullptr;
    }
}

void __dai_mutex_lock(void* handle) {
    auto* mutex = static_cast<std::mutex*>(handle);
    if (mutex) mutex->lock();
}

void __dai_mutex_unlock(void* handle) {
    auto* mutex = static_cast<std::mutex*>(handle);
    if (mutex) mutex->unlock();
}

void __dai_mutex_destroy(void* handle) {
    delete static_cast<std::mutex*>(handle);
}

uint8_t __dai_copy_file(const char* from, int64_t fromCount, const char* to,
                      int64_t toCount) {
    std::string source = __dai_path_string(from, fromCount);
    std::string destination = __dai_path_string(to, toCount);
    if (source.empty() || destination.empty()) return 0;
    FILE* in = std::fopen(source.c_str(), "rb");
    if (!in) return 0;
    FILE* out = std::fopen(destination.c_str(), "wb");
    if (!out) {
        std::fclose(in);
        return 0;
    }
    bool ok = true;
    char buffer[65536];
    size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (std::fwrite(buffer, 1, read, out) != read) {
            ok = false;
            break;
        }
    }
    if (std::ferror(in)) ok = false;
    std::fclose(in);
    std::fclose(out);
    return ok ? 1 : 0;
}

// --- command line arguments ----------------------------------------------
static std::vector<std::string> g_command_line;

void __dai_set_command_line_arguments(int argc, const char* const* argv) {
    g_command_line.clear();
    for (int i = 0; i < argc; ++i) {
        g_command_line.push_back(argv[i] ? argv[i] : "");
    }
}

struct DaiStringSlice {
    int64_t count;
    const void* data;
};

static std::vector<DaiStringSlice> g_command_line_slices;

const void* __dai_command_line_arguments(int64_t* outCount) {
    g_command_line_slices.clear();
    for (const std::string& arg : g_command_line) {
        g_command_line_slices.push_back({static_cast<int64_t>(arg.size()), arg.data()});
    }
    if (outCount) *outCount = static_cast<int64_t>(g_command_line_slices.size());
    return g_command_line_slices.empty() ? nullptr : g_command_line_slices.data();
}

// --- system / directories -------------------------------------------------
const char* __dai_executable_path(int64_t* outLength) {
    static std::string path;
    if (g_command_line.empty()) {
        path.clear();
    } else {
#ifdef _WIN32
        char buffer[4096];
        DWORD length = GetModuleFileNameA(nullptr, buffer, sizeof(buffer));
        if (length > 0 && length < sizeof(buffer)) {
            path.assign(buffer, length);
        } else {
            path = g_command_line[0];
        }
#else
        // argv[0] is the script path passed to dai, not the executable; ask
        // the kernel for the real one.
        char buffer[4096];
        ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
        if (length > 0) {
            buffer[length] = '\0';
            path.assign(buffer, static_cast<size_t>(length));
        } else {
            path = g_command_line[0];
        }
#endif
    }
    if (outLength) *outLength = static_cast<int64_t>(path.size());
    return path.data();
}

uint8_t __dai_set_working_directory(const char* path, int64_t pathCount) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
#ifdef _WIN32
    return _chdir(p.c_str()) == 0 ? 1 : 0;
#else
    return chdir(p.c_str()) == 0 ? 1 : 0;
#endif
}

const char* __dai_get_working_directory(int64_t* outLength) {
    static std::string path;
#ifdef _WIN32
    char buffer[4096];
    if (_getcwd(buffer, sizeof(buffer))) {
        path = buffer;
    } else {
        path.clear();
    }
#else
    char buffer[4096];
    if (getcwd(buffer, sizeof(buffer))) {
        path = buffer;
    } else {
        path.clear();
    }
#endif
    if (outLength) *outLength = static_cast<int64_t>(path.size());
    return path.data();
}

uint8_t __dai_delete_directory(const char* path, int64_t pathCount) {
    std::string p = __dai_path_string(path, pathCount);
    if (p.empty()) return 0;
#ifdef _WIN32
    return _rmdir(p.c_str()) == 0 ? 1 : 0;
#else
    return rmdir(p.c_str()) == 0 ? 1 : 0;
#endif
}

// Layouts shared with the "File_Utilities" module. Keep in sync with
// "File_Visit_Info" in modules/File/module.jai.
namespace {
struct DaiString {
    int64_t count;
    const char* data;
};
struct DaiDirEntry {
    DaiString short_name;
    DaiString full_name;
    uint8_t is_directory;
};

char* copy_string(const std::string& text) {
    char* buffer = static_cast<char*>(std::malloc(text.size() + 1));
    if (!buffer) return nullptr;
    std::memcpy(buffer, text.data(), text.size());
    buffer[text.size()] = '\0';
    return buffer;
}
} // namespace

void* __dai_list_directory(const char* path, int64_t pathCount, int64_t* outCount) {
    if (outCount) *outCount = 0;
    std::string dir = __dai_path_string(path, pathCount);
    if (dir.empty()) return nullptr;

    std::vector<DaiDirEntry> entries;
    auto add = [&](const std::string& name, bool isDirectory) {
        std::string full = dir;
        if (full.back() != '\\' && full.back() != '/') full += '/';
        full += name;
        DaiDirEntry entry;
        entry.short_name.count = static_cast<int64_t>(name.size());
        entry.short_name.data = copy_string(name);
        entry.full_name.count = static_cast<int64_t>(full.size());
        entry.full_name.data = copy_string(full);
        entry.is_directory = isDirectory ? 1 : 0;
        entries.push_back(entry);
    };

#ifdef _WIN32
    std::string pattern = dir;
    if (pattern.back() != '\\' && pattern.back() != '/') pattern += '\\';
    pattern += '*';
    WIN32_FIND_DATAA data;
    HANDLE handle = FindFirstFileA(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    do {
        std::string name = data.cFileName;
        if (name == "." || name == "..") continue;
        add(name, (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    } while (FindNextFileA(handle, &data));
    FindClose(handle);
#else
    DIR* handle = opendir(dir.c_str());
    if (!handle) return nullptr;
    while (dirent* entry = readdir(handle)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        bool isDirectory = entry->d_type == DT_DIR;
        // Some filesystems report DT_UNKNOWN, so fall back to stat.
        if (entry->d_type == DT_UNKNOWN) {
            std::string full = dir;
            if (full.back() != '/' && full.back() != '\\') full += '/';
            full += name;
            struct stat info;
            isDirectory = stat(full.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
        }
        add(name, isDirectory);
    }
    closedir(handle);
#endif

    if (entries.empty()) return nullptr;
    void* block = std::malloc(sizeof(DaiDirEntry) * entries.size());
    if (!block) return nullptr;
    std::memcpy(block, entries.data(), sizeof(DaiDirEntry) * entries.size());
    if (outCount) *outCount = static_cast<int64_t>(entries.size());
    return block;
}

void __dai_free_directory_listing(void* entries, int64_t count) {
    if (!entries) return;
    DaiDirEntry* list = static_cast<DaiDirEntry*>(entries);
    for (int64_t i = 0; i < count; ++i) {
        std::free(const_cast<char*>(list[i].short_name.data));
        std::free(const_cast<char*>(list[i].full_name.data));
    }
    std::free(entries);
}

// "build.jai" scripts call add_executable, which forwards here.
void __dai_build_add_executable(int64_t nameLen, const char* nameData, int64_t fileLen,
                              const char* fileData) {
    dai::recordBuildJob(nameData, nameLen, fileData, fileLen);
}

#ifdef DAI_RUNTIME_OBJECT
// The compiler workspace API is implemented by the compiler executable. A
// target that imports the "Compiler" module still carries references to these
// symbols, so the runtime object offers inert definitions for linking.
int64_t __dai_compiler_create_workspace(int64_t count, const char* data) {
    (void)count;
    (void)data;
    return 0;
}

void __dai_compiler_destroy_workspace(int64_t workspace) {
    (void)workspace;
}

void __dai_compiler_begin_intercept(int64_t workspace) {
    (void)workspace;
}

void __dai_compiler_end_intercept(int64_t workspace) {
    (void)workspace;
}

void __dai_compiler_set_output(int64_t workspace, int64_t outputType, int64_t count,
                               const char* data) {
    (void)workspace;
    (void)outputType;
    (void)count;
    (void)data;
}

void __dai_compiler_add_import_path(int64_t workspace, int64_t count, const char* data) {
    (void)workspace;
    (void)count;
    (void)data;
}

void __dai_compiler_remap_import(int64_t workspace, int64_t libraryCount,
                                 const char* libraryData, int64_t fromCount,
                                 const char* fromData, int64_t toCount, const char* toData) {
    (void)workspace;
    (void)libraryCount;
    (void)libraryData;
    (void)fromCount;
    (void)fromData;
    (void)toCount;
    (void)toData;
}

void __dai_compiler_add_build_file(int64_t workspace, int64_t count, const char* data) {
    (void)workspace;
    (void)count;
    (void)data;
}

int64_t __dai_compiler_wait_message(int64_t* kind, int64_t* workspace, int64_t* errorCode) {
    if (kind) *kind = 5;
    if (workspace) *workspace = 0;
    if (errorCode) *errorCode = 2;
    return 0;
}
#endif // DAI_RUNTIME_OBJECT

} // extern "C"

namespace dai {

namespace {
std::vector<BuildJob> g_buildJobs;
bool g_scriptDoOutput = false;
bool g_scriptOptionsSet = false;
std::string g_scriptOutputPath;
std::string g_scriptOutputName;
} // namespace

void recordBuildJob(const char* name, int64_t nameLen, const char* file, int64_t fileLen) {
    BuildJob job;
    if (name && nameLen > 0) job.name.assign(name, static_cast<size_t>(nameLen));
    if (file && fileLen > 0) job.file.assign(file, static_cast<size_t>(fileLen));
    g_buildJobs.push_back(std::move(job));
}

const std::vector<BuildJob>& buildJobs() {
    return g_buildJobs;
}

void clearBuildJobs() {
    g_buildJobs.clear();
}

void setScriptBuildOptions(bool doOutput, const std::string& outputPath,
                           const std::string& outputName) {
    g_scriptDoOutput = doOutput;
    g_scriptOptionsSet = true;
    g_scriptOutputPath = outputPath;
    g_scriptOutputName = outputName;
}

// Build_Options.temporary_storage_size defaults to 32768.
static int64_t g_scriptTemporaryStorageSize = 32768;

void setScriptTemporaryStorageSize(int64_t bytes) {
    g_scriptTemporaryStorageSize = bytes < 0 ? 0 : bytes;
}

int64_t scriptTemporaryStorageSize() {
    return g_scriptTemporaryStorageSize;
}

bool scriptBuildRequested() {
    return g_scriptOptionsSet && g_scriptDoOutput;
}

const std::string& scriptOutputPath() {
    return g_scriptOutputPath;
}

const std::string& scriptOutputName() {
    return g_scriptOutputName;
}

} // namespace dai
