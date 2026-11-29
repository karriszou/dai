#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Called by build scripts through a "#foreign" declaration.
extern "C" void __dai_build_add_executable(int64_t nameLen, const char* nameData,
                                         int64_t fileLen, const char* fileData);

namespace dai {

// One target registered by a "build.jai" script via add_executable.
struct BuildJob {
    std::string name;
    std::string file;
};

void recordBuildJob(const char* name, int64_t nameLen, const char* file, int64_t fileLen);
const std::vector<BuildJob>& buildJobs();
void clearBuildJobs();

// Output settings a "build.jai" script passes to Compiler.set_build_options_dc.
// A jacket-style script only "#loads" the program and tweaks these, so the
// driver compiles the loaded entry point with them.
void setScriptBuildOptions(bool doOutput, const std::string& outputPath,
                           const std::string& outputName);
// Initial temporary-storage size chosen by the build script's
// "set_build_options" (Build_Options.temporary_storage_size).
void setScriptTemporaryStorageSize(int64_t bytes);
int64_t scriptTemporaryStorageSize();
bool scriptBuildRequested();
const std::string& scriptOutputPath();
const std::string& scriptOutputName();

} // namespace dai

// Runtime support routines exposed to JIT-compiled Dai code. These are
// registered with LLVMAddSymbol by the execution engine, so they must have
// external C linkage.
extern "C" {
void __dai_print_reset();
int64_t __dai_print_total();
void __dai_print_bytes(const char* data, int64_t len);
void __dai_print_stream(int64_t toStderr);
void __dai_print_i64(int64_t value);
void __dai_print_u64(uint64_t value);
// Prints an integer using context.print_style.default_format_int.
void __dai_print_int_style(int64_t value, int64_t base, int64_t minimumDigits,
                           int32_t padding, int64_t digitsPerComma, int64_t commaCount,
                           const char* commaData, int32_t isSigned);
// Reports a formatting fault the way an assertion does, then aborts.
void __dai_format_fail(const char* message);
void __dai_print_f64(double value);
void __dai_print_bool(uint8_t value);
void __dai_print_str(int64_t count, const char* data);
// Prints a string as an aggregate member: quoted, with newlines escaped.
void __dai_print_quoted_str(int64_t count, const char* data);
void __dai_print_ptr(const void* value);
void __dai_print_char(uint8_t value);
// Prints the value described by a runtime type descriptor (a boxed "Any").
void __dai_print_described_value(const void* descriptor, const void* data);
// Prints a type's name from its runtime Type_Info descriptor.
void __dai_print_type_info(const void* descriptor);
// Renders a "FormatInt" / "FormatFloat" wrapper value.
void __dai_print_format_int(const void* format);
void __dai_print_format_float(const void* format);
// Prints a run-time format string with boxed values ({tag, payload} layout).
void __dai_print_dynamic(const char* fmt, int64_t fmtLen, const void* anys, int64_t count,
                       uint8_t addNewline);
void __dai_exit(int64_t code);
void* __dai_alloc(int64_t size);
void* __dai_resize(void* ptr, int64_t newSize);
void __dai_dealloc(void* ptr);

// Default allocator used to initialize "context.allocator". These match the
// internal procedure ABI (a single result is returned directly).
void* __dai_default_alloc(void* allocator, int64_t size, int64_t alignment,
                          void* oldMemory, int64_t oldSize);
void __dai_default_free(void* allocator, void* memory);
void __dai_sleep_ms(int64_t milliseconds);
int64_t __dai_current_time_seconds();
// Fill a Jai "tm" (nine 32-bit ints) with the broken-down time, returning 0 on
// success. These back Basic's "localtime_r" and "gmtime_r".
int32_t __dai_localtime64(void* result, const int64_t* seconds);
int32_t __dai_gmtime64(void* result, const int64_t* seconds);

// "tprint" captures formatted output into a fresh string buffer.
void __dai_capture_begin();
const char* __dai_capture_end(int64_t* outLength);
// Frees a buffer returned by __dai_capture_end once its bytes were copied.
void __dai_capture_release(void* data);

// Appends bytes to a Jai "[..] u8" builder. The pointer must address the
// dynamic array value itself (count, data, capacity).
void __dai_builder_append_bytes(void* builder, const char* data, int64_t length,
                                int64_t header_bytes, int64_t inline_bytes,
                                void* allocator_proc, void* allocator_data);

// Random number generator.
void __dai_random_seed(uint64_t seed);
uint64_t __dai_random_next();

// String helpers.
void* __dai_to_c_string(const char* data, int64_t count);
int64_t __dai_c_style_strlen(const char* data);
int64_t __dai_memcmp(const void* a, const void* b, int64_t count);

// Stack switching for "Extensions/Io" fibers. A Fiber_Context keeps the
// platform's fiber in its "sp" slot; the thread itself becomes a fiber on the
// first switch.
void __dai_fiber_init(void* context, void* stack, int64_t size, void* entry, void* data);
// "contextPointer"/"contextSize" describe the thread's "context" value, which
// each fiber keeps its own copy of across a switch.
void __dai_fiber_switch(void* from, void* to, void* contextPointer, int64_t contextSize);
void __dai_fiber_free(void* context);

// File system helpers backing the built-in "File" module.
void* __dai_file_open(const char* path, int64_t pathCount, uint8_t forWriting,
                    uint8_t keepExistingContent);
int64_t __dai_file_length(void* handle);
uint8_t __dai_file_set_position(void* handle, int64_t position);
uint8_t __dai_file_write(void* handle, const char* data, int64_t count);
uint8_t __dai_file_read(void* handle, char* data, int64_t count);
uint8_t __dai_file_close(void* handle);
uint8_t __dai_write_entire_file(const char* path, int64_t pathCount, const char* data,
                              int64_t count);
void* __dai_read_entire_file(const char* path, int64_t pathCount, int64_t* outCount);
uint8_t __dai_make_directory(const char* path, int64_t pathCount);
uint8_t __dai_file_exists(const char* path, int64_t pathCount);
uint8_t __dai_file_delete(const char* path, int64_t pathCount);
int64_t __dai_file_modtime_and_size(const char* path, int64_t pathCount,
                                  int64_t* outSize);

// Thread and mutex helpers backing the built-in "Thread" module.
void* __dai_thread_create(void (*entry)(void*), void* data);
void __dai_thread_join(void* handle);
void* __dai_mutex_create();
void __dai_mutex_lock(void* handle);
void __dai_mutex_unlock(void* handle);
void __dai_mutex_destroy(void* handle);

uint8_t __dai_copy_file(const char* from, int64_t fromCount, const char* to,
                      int64_t toCount);
uint8_t __dai_delete_directory(const char* path, int64_t pathCount);
// Jai-style ("Allocator_Mode") entry point installed in "default_allocator".
void* __dai_default_allocator_proc(int64_t mode, int64_t size, int64_t alignment,
                                   void* oldPointer, void* data);
// Same entry point for the temporary (bump) allocator installed in "temp".
void* __dai_temp_allocator_proc(int64_t mode, int64_t size, int64_t alignment,
                                void* oldPointer, void* data);
// Packs the top bit of each of "width" bytes into the low "width" bits of the
// result. Backs the "#intrinsic sign_mask" of "Extensions/SIMD".
uint64_t __dai_sign_mask(const uint8_t* source, int64_t width);
// "dest[i] = table[indices[i]]" for "width" bytes. Backs the "#intrinsic
// byte_lookup" of "Extensions/SIMD".
void __dai_byte_lookup(uint8_t* dest, const uint8_t* table, const uint8_t* indices,
                       int64_t width);
// CPUID, for `#asm { cpuid a, b, c, d; }`: a/c are inputs and outputs, all four
// registers come back through the pointers.
void __dai_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* a, uint32_t* b,
                 uint32_t* c, uint32_t* d);
// RDTSC/RDTSCP and single RDRAND/RDSEED attempts, for `#asm { rdtsc ...; }` and
// the Machine_X64 wrappers.
uint64_t __dai_rdtsc();
uint64_t __dai_rdtscp(uint32_t* auxiliary);
int32_t __dai_rdrand64(uint64_t* result);
int32_t __dai_rdseed64(uint64_t* result);
// AESDEC and PSHUFB on one 128-bit vector, for `#asm { aesdec a, b; }` and
// `#asm { pshufb a, b; }`. A host without the instruction leaves zero.
void __dai_aesdec128(const void* a, const void* b, void* out);
void __dai_pshufb128(const void* a, const void* b, void* out);
// Lists the entries of a directory. The result is a heap block of
// { short_name: string, full_name: string, is_directory: bool } records, freed
// with __dai_free_directory_listing.
void* __dai_list_directory(const char* path, int64_t pathCount, int64_t* outCount);
void __dai_free_directory_listing(void* entries, int64_t count);

// Process/system helpers backing the built-in "System" module and Basic.
const char* __dai_executable_path(int64_t* outLength);
uint8_t __dai_set_working_directory(const char* path, int64_t pathCount);
const char* __dai_get_working_directory(int64_t* outLength);

// Command line arguments (argv including the executable path).
void __dai_set_command_line_arguments(int argc, const char* const* argv);
const void* __dai_command_line_arguments(int64_t* outCount);
const char* __dai_format_int(int64_t value, int64_t base, int64_t minimumDigits,
                           int64_t digitsPerComma, const char* comma, int64_t commaLength,
                           int64_t* outLength);
// Formats a float with a minimum integer width, a fixed number of trailing
// digits, optional zero removal, and an optional scientific mode.
const char* __dai_format_float(double value, int64_t width, int64_t trailingWidth,
                             int64_t zeroRemoval, int64_t scientific, int64_t* outLength);

// Bump-allocator backing the temporary allocator ("context.temp_allocator").
void* __dai_temp_alloc(void* allocator, int64_t size, int64_t alignment,
                       void* oldMemory, int64_t oldSize);
void __dai_temp_free(void* allocator, void* memory);
void __dai_temp_reset(void* context);

// Wires the built-in context allocators when running as a standalone
// executable instead of through the JIT.
void __dai_init_context(void* context);

// Dynamic array storage goes through the context allocator so that custom
// allocators (for example an arena) also back "array_add"/"array_resize".
void* __dai_array_grow(void* context, void* oldData, int64_t newBytes, int64_t alignment,
                     int64_t oldBytes);
void __dai_array_release(void* context, void* data);
// Removes the element at "index" from a {count, data, capacity} array header,
// shifting the remaining elements down to preserve order.
void __dai_array_ordered_remove_by_index(void* array, int64_t index, int64_t elementSize);
void __dai_assert_fail(const char* message, int64_t line);
int64_t __dai_string_eq(int64_t aLen, const char* aData, int64_t bLen, const char* bData);
int64_t __dai_string_cmp(int64_t aLen, const char* aData, int64_t bLen, const char* bData);
int64_t __dai_time_ns();
double __dai_seconds_since_init();
double __dai_sin(double x);
double __dai_cos(double x);
double __dai_tan(double x);
double __dai_atan2(double y, double x);
double __dai_pow(double x, double y);
double __dai_sqrt(double x);
}
