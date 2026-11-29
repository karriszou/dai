#pragma once

#include <stdexcept>
#include <string>
#include <utility>

namespace dai {

struct SourceLoc {
    int line = 1;
    int column = 1;
};

// The file whose declarations are currently being checked. An error that does
// not name a file inherits this one, so a procedure from a module or a loaded
// file is reported against its own source instead of the file that triggered
// the check.
void setDiagnosticFile(const std::string& file);
const std::string& diagnosticFile();

class CompileError : public std::runtime_error {
public:
    CompileError(SourceLoc loc, const std::string& message)
        : std::runtime_error(message), loc(loc), file(diagnosticFile()) {}

    // An error whose location is in a file other than the one the caller
    // happens to be compiling (used when merging imported modules).
    CompileError(std::string file, SourceLoc loc, const std::string& message)
        : std::runtime_error(message), loc(loc), file(std::move(file)) {}

    // "code" is the diagnosis name shown as "error[code]:" ("metaprogram-report").
    CompileError(SourceLoc loc, const std::string& message, std::string code)
        : std::runtime_error(message), loc(loc), file(diagnosticFile()),
          code(std::move(code)) {}
    CompileError(std::string file, SourceLoc loc, const std::string& message,
                 std::string code)
        : std::runtime_error(message), loc(loc), file(std::move(file)),
          code(std::move(code)) {}

    SourceLoc loc;
    std::string file;
    std::string code;
};

std::string formatError(const std::string& file, const CompileError& e);

} // namespace dai
