#ifndef TOYC_CODEGEN_H
#define TOYC_CODEGEN_H
#include <string>
#include "ir.h"
namespace toyir {
std::string generateAssembly(const ModuleIR& module, bool optimize = false);
bool writeAssembly(const ModuleIR& module,const std::string& path="output.s");
}
#endif
