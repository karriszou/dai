#include "diagnostics.h"

#include <sstream>

namespace dai {

namespace {
std::string g_diagnosticFile;
} // namespace

void setDiagnosticFile(const std::string& file) { g_diagnosticFile = file; }

const std::string& diagnosticFile() { return g_diagnosticFile; }

std::string formatError(const std::string& file, const CompileError& e) {
    std::ostringstream out;
    const std::string& source = e.file.empty() ? file : e.file;
    out << source << ":" << e.loc.line << ":" << e.loc.column << ": error";
    if (!e.code.empty()) out << "[" << e.code << "]";
    out << ": " << e.what();
    return out.str();
}

} // namespace dai
